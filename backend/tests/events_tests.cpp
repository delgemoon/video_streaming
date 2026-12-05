#include "http/events.hpp"
#include "http/playlist_registry.hpp"

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/test/unit_test.hpp>

using namespace vsp;
namespace asio = boost::asio;
using namespace std::chrono_literals;

BOOST_AUTO_TEST_CASE(sse_fanout_heartbeat_and_unsubscribe) {
    asio::io_context ioc;
    EventBroker broker(ioc.get_executor());
    auto one = broker.subscribe();
    auto two = broker.subscribe();
    BOOST_CHECK_EQUAL(broker.subscriber_count(), 2);
    broker.publish("live.updated", {{"id", "camera"}});
    for (auto& ch : {one, two}) {
        bool received = false;
        ch->try_receive([&](boost::system::error_code ec, std::string frame) {
            BOOST_CHECK(!ec);
            BOOST_CHECK_EQUAL(frame, "event: live.updated\ndata: {\"id\":\"camera\"}\n\n");
            received = true;
        });
        BOOST_CHECK(received);
    }
    broker.unsubscribe(one);
    BOOST_CHECK_EQUAL(broker.subscriber_count(), 1);
    broker.heartbeat();
    bool received = false;
    two->try_receive([&](boost::system::error_code ec, std::string frame) {
        BOOST_CHECK(!ec);
        BOOST_CHECK_EQUAL(frame, ": ping\n\n");
        received = true;
    });
    BOOST_CHECK(received);
    broker.unsubscribe(two);
    BOOST_CHECK_EQUAL(broker.subscriber_count(), 0);
}

BOOST_AUTO_TEST_CASE(slow_sse_client_does_not_block_publisher) {
    asio::io_context ioc;
    EventBroker broker(ioc.get_executor());
    auto ch = broker.subscribe();
    for (int i = 0; i < 300; ++i) broker.publish("test", i);
    unsigned received = 0;
    while (ch->try_receive([&](boost::system::error_code, std::string) { ++received; })) {}
    BOOST_CHECK_EQUAL(received, 256);
}

BOOST_AUTO_TEST_CASE(playlist_unknown_satisfied_and_final_return_immediately) {
    asio::io_context ioc;
    PlaylistRegistry registry;
    const std::filesystem::path path = "/test/index.m3u8";
    auto unknown = asio::co_spawn(ioc, registry.wait_for(path, 10, 0, 10s), asio::use_future);
    ioc.run();
    BOOST_CHECK_NO_THROW(unknown.get());
    registry.publish(path, {.last_segment = 10, .last_part = 2});
    BOOST_CHECK(registry.is_live(path));
    for (const auto& [msn, part] : {std::pair{9, 100}, std::pair{10, -1}, std::pair{10, 2}}) {
        ioc.restart();
        auto ready = asio::co_spawn(ioc, registry.wait_for(path, msn, part, 10s), asio::use_future);
        ioc.run_for(100ms);
        BOOST_REQUIRE(ready.wait_for(0ms) == std::future_status::ready);
        BOOST_CHECK_NO_THROW(ready.get());
    }
    registry.publish(path, {.final = true});
    ioc.restart();
    auto final = asio::co_spawn(ioc, registry.wait_for(path, 999, 999, 10s), asio::use_future);
    ioc.run_for(100ms);
    BOOST_REQUIRE(final.wait_for(0ms) == std::future_status::ready);
    BOOST_CHECK_NO_THROW(final.get());
}

BOOST_AUTO_TEST_CASE(playlist_waiters_wake_on_publish_remove_and_timeout) {
    for (int scenario = 0; scenario < 3; ++scenario) {
        asio::io_context ioc;
        PlaylistRegistry registry;
        const std::filesystem::path path = "/test/index.m3u8";
        registry.publish(path, {.last_segment = 1, .last_part = 0});
        auto waiter = asio::co_spawn(ioc, registry.wait_for(path, 2, 1, 50ms), asio::use_future);
        ioc.poll();
        BOOST_CHECK(waiter.wait_for(0ms) != std::future_status::ready);
        if (scenario == 0) registry.publish(path, {.last_segment = 2, .last_part = 1});
        if (scenario == 1) registry.remove(path);
        ioc.restart();
        ioc.run_for(500ms);
        BOOST_REQUIRE(waiter.wait_for(0ms) == std::future_status::ready);
        BOOST_CHECK_NO_THROW(waiter.get());
        registry.remove(path);
        BOOST_CHECK(!registry.is_live(path));
    }
}
