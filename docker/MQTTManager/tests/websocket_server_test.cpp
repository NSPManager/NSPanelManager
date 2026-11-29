#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>
#include <websocket_server/websocket_server.hpp>

// A reload and the MQTT message thread both send a panel's status to the same retained topic, at the
// same time when the panel comes online during the reload. Storing the retained value was not
// synchronised, and two threads replacing the same JSON value at once crashed MQTTManager (SIGSEGV).
TEST(StompTopic, concurrent_updates_of_a_retained_topic_do_not_corrupt_it) {
  StompTopic topic("nspanel/test/status", "");
  topic.set_retained(true);

  constexpr int THREADS = 8;
  constexpr int UPDATES = 2000;
  std::vector<std::thread> threads;
  for (int t = 0; t < THREADS; t++) {
    threads.emplace_back([&topic, t] {
      for (int i = 0; i < UPDATES; i++) {
        // Big enough to allocate, so overlapping assignments free each other's memory.
        nlohmann::json status = {{"thread", t}, {"update", i}, {"warnings", nlohmann::json::array({"a long enough warning text", "another one"})}};
        if (i % 2 == 0) {
          topic.update_value(status);
        } else {
          topic.update_value(status.dump());
        }
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }

  EXPECT_EQ(topic.get_subscriber_count(), 0);
}
