#include <onnxruntime_cxx_api.h>

#include <iostream>
#include <filesystem>
#include <fstream>
#include <format>
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <expected>
#include <gst/video/video.h>

std::expected<std::vector<float>, std::string> get_rgb_image(const std::string &source,
                                                             int width, int height)
{
    gst_init(nullptr, nullptr);
    std::cout << "starting to get RGB image from " << source << std::endl;
    // gchar *uri = gst_filename_to_uri(source.c_str(), nullptr);
    // if (!uri)
    //     return std::unexpected("bad source path");
    std::string desc = std::format(
        "filesrc location=\"{}\" ! pngdec ! videoconvert ! videoscale "
        "! video/x-raw,format=RGB,width={},height={}"
        " ! appsink name=sink",
        source, width, height);
    std::cout << "GStreamer pipeline description: " << desc << std::endl;

    GError *err = nullptr;
    GstElement *p = gst_parse_launch(desc.c_str(), &err);
    if (!p || err)
    {
        std::cerr << "Failed to build GStreamer pipeline: " << (err ? err->message : "unknown error") << std::endl;
        std::string msg = err ? err->message : "cannot build thumbnail pipeline";
        if (err)
            g_error_free(err);
        if (p)
            gst_object_unref(p);
        return std::unexpected(msg);
    }
    gst_element_set_state(p, GST_STATE_PLAYING);
    GstAppSink *appsink = GST_APP_SINK(gst_bin_get_by_name(GST_BIN(p), "sink"));
    if (!appsink)
    {
        gst_object_unref(p);
        return std::unexpected("Failed to get appsink element");
    }

    GstSample *sample = gst_app_sink_pull_sample(appsink);
    if (!sample)
    {
        gst_object_unref(p);
        return std::unexpected("Failed to pull sample from appsink");
    }

    GstVideoInfo info;
    gst_video_info_init(&info);
    if (!gst_video_info_from_caps(&info, gst_sample_get_caps(sample)))
    {
        gst_sample_unref(sample);
        gst_object_unref(p);
        return std::unexpected("Failed to get video info from caps");
    }

    GstVideoFrame frame;
    if (!gst_video_frame_map(&frame, &info, gst_sample_get_buffer(sample), GST_MAP_READ))
    {
        gst_sample_unref(sample);
        gst_object_unref(p);
        return std::unexpected("Failed to map video frame");
    }
    const auto *data = static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&frame, 0));
    const int stride = GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0);
    const int gwidth = static_cast<int>(info.width);
    const int gheight = static_cast<int>(info.height);

    std::vector<float> rgb_image;
    rgb_image.reserve(static_cast<size_t>(gwidth) * gheight * 3);

    for (int y = 0; y < gheight; ++y)
    {
        for (int x = 0; x < gwidth; ++x)
        {
            for (int c = 0; c < 3; ++c)
            {
                auto index = y * stride + x * 3 + c;
                auto input_value = static_cast<float>(data[index]) / 255.0f;
                auto chw_index = c * gwidth * gheight + y * gwidth + x;
                if (chw_index >= rgb_image.size())
                    rgb_image.resize(static_cast<size_t>(gwidth) * gheight * 3);
                rgb_image[chw_index] = input_value;
            }
        }
    }

    // GstBuffer *buffer = gst_sample_get_buffer(sample);
    // GstMapInfo map;
    // if (!gst_buffer_map(buffer, &map, GST_MAP_READ))
    // {
    //     gst_sample_unref(sample);
    //     gst_object_unref(p);
    //     return std::unexpected("Failed to map buffer");
    // }

    // std::cout << "size of map " << map.size << std::endl;
    // std::vector<float> rgb_image(map.size);
    // uint8_t *data = map.data;
    // for (size_t i = 0; i < rgb_image.size(); i++)
    // {
    //     rgb_image[i] = static_cast<float>(data[i]) / 255.0f;
    //     if (i < 10) // print first 10 values for debugging
    //         std::cout << "rgb_image[" << i << "] = " << rgb_image[i] << std::endl;
    // }

    gst_video_frame_unmap(&frame);
    gst_sample_unref(sample);
    gst_object_unref(p);

    return rgb_image;
}
struct Detection
{
    int class_id;
    float confidence;
    float x1, y1, x2, y2;
};
float iou(const Detection &a, const Detection &b)
{
    float w = std::max(0.0f, std::min(a.x2, b.x2) - std::max(a.x1, b.x1));
    float h = std::max(0.0f, std::min(a.y2, b.y2) - std::max(a.y1, b.y1));
    float intersection = w * h;
    float area_a = std::max(0.0f, a.x2 - a.x1) * std::max(0.0f, a.y2 - a.y1);
    float area_b = std::max(0.0f, b.x2 - b.x1) * std::max(0.0f, b.y2 - b.y1);
    float union_area = area_a + area_b - intersection;
    return union_area > 0.0f ? intersection / union_area : 0.0f;
}
int main()
{
    Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "yolo_smoke");
    Ort::SessionOptions session_options;
    OrtCUDAProviderOptions cuda_options{};
    session_options.SetIntraOpNumThreads(1);
    session_options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_EXTENDED);
    session_options.AppendExecutionProvider_CUDA(cuda_options);
    session_options.AddConfigEntry("session.disable_cpu_ep_fallback", "1");
    Ort::Session session(env, "/run/media/tam/data/workspace/video-streaming/backend/yolo11n.onnx", session_options);
    Ort::AllocatorWithDefaultOptions allocator;
    size_t num_input_nodes = session.GetInputCount();
    for (size_t i = 0; i < num_input_nodes; i++)
    {
        auto input_name = session.GetInputNameAllocated(i, allocator);
        std::cout << "Input " << i << " : " << input_name.get() << std::endl;
    }

    size_t num_output_nodes = session.GetOutputCount();
    for (size_t i = 0; i < num_output_nodes; i++)
    {
        auto output_name = session.GetOutputNameAllocated(i, allocator);
        std::cout << "Output " << i << " : " << output_name.get() << std::endl;
    }

    auto input_name = session.GetInputNameAllocated(0, allocator);
    auto output_name = session.GetOutputNameAllocated(0, allocator);
    const char *input_names[] = {input_name.get()};
    const char *output_names[] = {output_name.get()};

    // get real frame
    auto start = std::chrono::high_resolution_clock::now();
    auto result = get_rgb_image("/run/media/tam/data/workspace/video-streaming/backend/frame.png", 640, 640);
    auto mid = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double> load_elapsed = mid - start;
    std::cout << "Time to load image: " << load_elapsed.count() << " seconds\n";
    if (!result)
        std::cerr << "Failed to get RGB image: " << result.error() << std::endl;
    else
    {
        auto rgb_image = result.value();
        std::vector<int64_t> input_tensor_shape = {1, 3, 640, 640};
        Ort::MemoryInfo memory_info = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::Value input_tensor = Ort::Value::CreateTensor<float>(memory_info, rgb_image.data(), rgb_image.size(), input_tensor_shape.data(), input_tensor_shape.size());
        for (int i = 0; i < 10; ++i)
        {
            session.Run(Ort::RunOptions{nullptr}, input_names, &input_tensor, 1, output_names, 1);
        }
        auto start_inference = std::chrono::high_resolution_clock::now();
        for (int i = 0; i < 100; i++)
        {
            session.Run(Ort::RunOptions{nullptr}, input_names, &input_tensor, 1, output_names, 1);
        }
        auto end_inference = std::chrono::high_resolution_clock::now();
        std::chrono::duration<double> inference_elapsed = end_inference - start_inference;
        std::cout << "Time for inference: " << inference_elapsed.count() << " seconds\n";
        auto output_tensors = session.Run(Ort::RunOptions{nullptr}, input_names, &input_tensor, 1, output_names, 1);
        auto shape = output_tensors[0].GetTensorTypeAndShapeInfo().GetShape();
        for (auto dim : shape)
            std::cout << dim << ' ';
        std::cout << '\n';
        // Use rgb_image as needed

        const float *data = output_tensors[0].GetTensorData<float>();
        std::ofstream file("output.csv");
        if (!file)
        {
            std::cerr << "Failed to open output.csv\n";
            return 1;
        }

        file << "cx,cy,w,h";
        for (int c = 0; c < 80; ++c)
            file << ",class_" << c;
        file << '\n';

        for (int i = 0; i < 8400; ++i)
        {
            for (int c = 0; c < 84; ++c)
            {
                if (c != 0)
                    file << ',';
                file << data[c * 8400 + i];
            }
            file << '\n';
        }

        file.close();
        if (!file)
        {
            std::cerr << "Failed to write output.csv\n";
            return 1;
        }
        std::vector<Detection> detections;
        for (int i = 0; i < 8400; ++i)
        {
            int class_id = 0;
            float confidence = 0.0f;
            for (int c = 0; c < 80; ++c)
            {
                float score = data[(4 + c) * 8400 + i];
                if (score > confidence)
                {
                    confidence = score;
                    class_id = c;
                }
            }
            if (confidence < 0.25f)
                continue;
            float cx = data[i];
            float cy = data[8400 + i];
            float w = data[2 * 8400 + i];
            float h = data[3 * 8400 + i];
            Detection det;
            det.class_id = class_id;
            det.confidence = confidence;
            det.x1 = cx - w / 2;
            det.y1 = cy - h / 2;
            det.x2 = cx + w / 2;
            det.y2 = cy + h / 2;
            detections.push_back(det);
            std::cout << "class=" << class_id
                      << " confidence=" << confidence
                      << " box=(" << det.x1 << ", " << det.y1
                      << ", " << det.x2 << ", " << det.y2 << ")\n";
        }

        std::sort(detections.begin(), detections.end(), [](const Detection &a, const Detection &b) {
            return a.confidence > b.confidence;
        });
        for (const auto &det : detections)
        {
            std::cout << "class=" << det.class_id
                      << " confidence=" << det.confidence
                      << " box=(" << det.x1 << ", " << det.y1
                      << ", " << det.x2 << ", " << det.y2 << ")\n";
        }

        std::vector<Detection> final_detections;
        for (const auto& candidate : detections) {
            bool duplicate = false;
            for (const auto& accepted : final_detections) {
                if (candidate.class_id == accepted.class_id &&
                    iou(candidate, accepted) > 0.45f) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) final_detections.push_back(candidate);
        }
        for (const auto &det : final_detections)
        {
            std::cout << "class=" << det.class_id
                      << " confidence=" << det.confidence
                      << " box=(" << det.x1 << ", " << det.y1
                      << ", " << det.x2 << ", " << det.y2 << ")\n";
        }
    }
    auto end = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double> elapsed = end - start;
    std::cout << "Elapsed time: " << elapsed.count() << " seconds\n";
}