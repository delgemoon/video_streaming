#!/usr/bin/env python3
"""Local RTSP camera for testing: serves a synthetic H.264 (+AAC) stream like an IP camera.

    rtsp-test-camera.py [--port 8554] [--path /cam] [--width 1280 --height 720 --fps 30]
                        [--kbps 3000] [--keyint-s 2] [--no-audio] [--flip-after N]

--inplace-flip-after N : N seconds after a client connects, change resolution/fps inside the running
                  session (new SPS/PPS, no reconnect) — exercises the mid-stream format-change path
--flip-after N  : after N seconds the server switches to a *different* resolution/framerate for
                  new connections (simulates a camera profile change — the client sees the change
                  on reconnect, which is how real cameras behave).
Ctrl-C (or killing the process) simulates the camera going offline.
"""
import argparse
import signal
import sys
import threading

import gi

gi.require_version("Gst", "1.0")
gi.require_version("GstRtspServer", "1.0")
from gi.repository import GLib, Gst, GstRtspServer  # noqa: E402


def launch(w, h, fps, kbps, keyint_s, audio, pattern):
    v = (f"videotestsrc is-live=true pattern={pattern} ! video/x-raw,format=I420 "
         f"! videoscale ! videorate ! capsfilter name=vcaps caps=video/x-raw,width={w},height={h},framerate={fps}/1 "
         f"! timeoverlay halignment=center valignment=center font-desc=\"Sans 40\" "
         f"! x264enc tune=zerolatency speed-preset=veryfast bitrate={kbps} key-int-max={fps * keyint_s} bframes=0 "
         f"! h264parse config-interval=1 ! rtph264pay name=pay0 pt=96")
    a = (" audiotestsrc is-live=true wave=ticks ! audio/x-raw,rate=48000,channels=2 ! avenc_aac bitrate=128000 "
         "! aacparse ! rtpmp4gpay name=pay1 pt=97") if audio else ""
    return "( " + v + a + " )"
def launch_file_source(file_path: str):
    return f"( filesrc location={file_path} ! qtdemux name=demux demux.video_0 ! queue ! h264parse ! rtph264pay name=pay0 pt=96 demux.audio_0 ! queue ! aacparse ! rtpmp4gpay name=pay1 pt=97 )"

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8554)
    ap.add_argument("--path", default="/cam")
    ap.add_argument("--file", default="", help="path to a video file to stream instead of the test pattern")
    ap.add_argument("--width", type=int, default=1280)
    ap.add_argument("--height", type=int, default=720)
    ap.add_argument("--fps", type=int, default=30)
    ap.add_argument("--kbps", type=int, default=3000)
    ap.add_argument("--keyint-s", type=int, default=2)
    ap.add_argument("--no-audio", action="store_true")
    ap.add_argument("--user", default="")
    ap.add_argument("--password", default="")
    ap.add_argument("--flip-after", type=float, default=0, help="seconds after start to switch to 640x360@15 for new clients")
    ap.add_argument("--inplace-flip-after", type=float, default=0,
                    help="seconds after a client connects to change resolution/fps *inside* the running RTP session "
                         "(new SPS/PPS, no reconnect) — exercises the server's mid-stream format-change path")
    args = ap.parse_args()

    Gst.init(None)
    server = GstRtspServer.RTSPServer()
    server.set_service(str(args.port))
    mounts = server.get_mount_points()

    factory = GstRtspServer.RTSPMediaFactory()
    if args.file:
        factory.set_launch(launch_file_source(args.file))
    else:
        factory.set_launch(launch(args.width, args.height, args.fps, args.kbps, args.keyint_s, not args.no_audio, "ball"))
    factory.set_shared(True)
    factory.set_latency(0)
    mounts.add_factory(args.path, factory)

    if args.user:
        auth = GstRtspServer.RTSPAuth()
        token = GstRtspServer.RTSPToken()
        token.set_string("media.factory.role", "user")
        basic = GstRtspServer.RTSPAuth.make_basic(args.user, args.password)
        auth.add_basic(basic, token)
        server.set_auth(auth)
        perms = GstRtspServer.RTSPPermissions()
        perms.add_role("user")
        perms.add_permission_for_role("user", "media.factory.access", True)
        perms.add_permission_for_role("user", "media.factory.construct", True)
        factory.add_role_from_structure(Gst.Structure.new_from_string(
            "user, media.factory.access=(boolean)true, media.factory.construct=(boolean)true"))

    medias = []
    if args.inplace_flip_after > 0:
        def on_media(_f, media):
            medias.append(media)
            def inplace():
                el = media.get_element()
                vc = el.get_by_name("vcaps")
                if vc is None:
                    print("camera: no capsfilter in media (already gone?)", flush=True)
                    return False
                print("camera: in-place switch to 960x540@20 (same RTP session)", flush=True)
                vc.set_property("caps", Gst.Caps.from_string("video/x-raw,width=960,height=540,framerate=20/1"))
                # like a real camera, later sessions also get the new profile
                factory.set_launch(launch(960, 540, 20, 1500, args.keyint_s, not args.no_audio, "smpte"))
                factory.disconnect(handler)
                return False
            GLib.timeout_add(int(args.inplace_flip_after * 1000), inplace)
        handler = factory.connect("media-configure", on_media)

    if server.attach(None) == 0:
        print(f"camera: cannot listen on port {args.port} (in use?)", file=sys.stderr, flush=True)
        sys.exit(1)
    cred = f"{args.user}:{args.password}@" if args.user else ""
    print(f"rtsp camera ready at rtsp://{cred}127.0.0.1:{args.port}{args.path}  "
          f"({args.width}x{args.height}@{args.fps}, {args.kbps} kbps, keyint {args.keyint_s}s, "
          f"{'no audio' if args.no_audio else 'AAC'})", flush=True)

    loop = GLib.MainLoop()

    if args.flip_after > 0:
        def flip():
            print(f"camera: switching profile to 640x360@15 for new connections and dropping current clients", flush=True)
            factory.set_launch(launch(640, 360, 15, 800, args.keyint_s, not args.no_audio, "smpte"))
            # kick current sessions so clients reconnect and see the new profile
            pool = server.get_session_pool()
            pool.filter(lambda p, s: GstRtspServer.RTSPFilterResult.REMOVE)
            return False
        GLib.timeout_add(int(args.flip_after * 1000), flip)

    def stop(*_):
        print("camera: shutting down", flush=True)
        loop.quit()

    signal.signal(signal.SIGINT, stop)
    signal.signal(signal.SIGTERM, stop)
    loop.run()


if __name__ == "__main__":
    main()
