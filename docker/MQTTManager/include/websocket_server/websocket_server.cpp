#include <algorithm>
#include <boost/algorithm/string.hpp>
#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/classification.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/replace.hpp>
#include <boost/algorithm/string/split.hpp>
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <cstddef>
#include <exception>
#include <fmt/core.h>
#include <ixwebsocket/IXConnectionState.h>
#include <ixwebsocket/IXWebSocket.h>
#include <ixwebsocket/IXWebSocketCloseConstants.h>
#include <ixwebsocket/IXWebSocketHandshake.h>
#include <ixwebsocket/IXWebSocketHttpHeaders.h>
#include <ixwebsocket/IXWebSocketMessageType.h>
#include <ixwebsocket/IXWebSocketPerMessageDeflate.h>
#include <ixwebsocket/IXWebSocketServer.h>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <spdlog/spdlog.h>
#include <string>
#include <sys/socket.h>
#include <utility>
#include <websocket_server/websocket_server.hpp>

StompTopic::StompTopic(std::string topic, std::string current_value) : _topic_name(topic), _current_value(current_value) {
}

std::string StompTopic::get_name() const {
  return _topic_name;
}

void StompTopic::subscribe(ix::WebSocket &webSocket, std::string subscription_id) {
  std::unique_lock<std::shared_mutex> _lock_guard(this->_subscribers_mutex);
  _subscribers.push_back(std::make_pair(&webSocket, subscription_id));

  if (this->_retained) {
    SPDLOG_DEBUG("Subscribed to retained topic. Will send message.");
    StompFrame frame;
    frame.type = StompFrame::MessageType::MESSAGE;
    frame.headers["message-id"] = this->_new_message_id();
    frame.headers["destination"] = this->_topic_name;
    frame.headers["subscription"] = subscription_id;

    {
      // Copy the value: another thread may update it while the frame is sent.
      std::lock_guard<std::mutex> value_lock(this->_value_mutex);
      if (this->_current_json_data.empty()) {
        frame.headers["content-type"] = "text/plain";
        frame.body = this->_current_value;
      } else {
        frame.headers["content-type"] = "application/json";
        frame.body = this->_current_json_data.dump();
      }
    }
    WebsocketServer::send_stomp_frame(frame, webSocket);
  }
}

void StompTopic::unsubscribe(ix::WebSocket &webSocket, std::string subscription_id) {
  std::unique_lock<std::shared_mutex> _lock_guard(this->_subscribers_mutex);
  _subscribers.erase(std::remove_if(_subscribers.begin(), _subscribers.end(), [&webSocket, &subscription_id](const auto &pair) {
                       return pair.first == &webSocket && (pair.second == subscription_id || subscription_id.empty()); // An empty ID is used to unsubscribe all subscriptions for the given WebSocket.
                     }),
                     _subscribers.end());
}

std::string StompTopic::_new_message_id() {
  // boost::uuids::random_generator is not thread safe.
  std::lock_guard<std::mutex> value_lock(this->_value_mutex);
  return boost::uuids::to_string(this->_uuid_generator());
}

void StompTopic::_send_to_subscribers(const std::string &value) {
  if (this->get_subscriber_count() == 0) {
    return;
  }
  StompFrame frame;
  frame.type = StompFrame::MessageType::MESSAGE;
  frame.headers["message-id"] = this->_new_message_id();
  frame.headers["content-type"] = "text/plain";
  frame.headers["destination"] = this->_topic_name;
  frame.body = value;

  std::shared_lock<std::shared_mutex> _lock_guard(this->_subscribers_mutex);
  for (auto &subscriber : _subscribers) {
    frame.headers["subscription"] = subscriber.second;
    WebsocketServer::send_stomp_frame(frame, *subscriber.first);
  }
}

void StompTopic::update_value(std::string value) {
  std::lock_guard<std::mutex> update_lock(this->_update_mutex);
  if (this->_retained) {
    std::lock_guard<std::mutex> value_lock(this->_value_mutex);
    this->_current_value = value;
  }
  this->_send_to_subscribers(value);
}

void StompTopic::update_value(nlohmann::json &data) {
  std::lock_guard<std::mutex> update_lock(this->_update_mutex);
  if (this->_retained) {
    std::lock_guard<std::mutex> value_lock(this->_value_mutex);
    this->_current_json_data = data;
  }
  if (this->get_subscriber_count() > 0) {
    this->_send_to_subscribers(data.dump());
  }
}

void StompTopic::set_retained(bool retained) {
  SPDLOG_TRACE("Setting topic '{}' to retained? {}", this->_topic_name, retained ? "Yes" : "No");
  this->_retained = retained;
}

int StompTopic::get_subscriber_count() {
  std::shared_lock<std::shared_mutex> _lock_guard(this->_subscribers_mutex);
  return this->_subscribers.size();
}

/*
 *********************
 ** WebsocketServer **
 *********************
 */

void WebsocketServer::start() {
  if (WebsocketServer::_server == nullptr) {
    SPDLOG_DEBUG("Creating new ix::WebSocketServer.");
    WebsocketServer::_server = new ix::WebSocketServer(8002, "0.0.0.0");
  }

  WebsocketServer::_server->setOnClientMessageCallback(WebsocketServer::_websocket_message_callback);

  SPDLOG_DEBUG("Start listening for websocket connection on 0.0.0.0:8002.");
  while (true) {
    auto result = WebsocketServer::_server->listen();
    if (result.first) {
      SPDLOG_DEBUG("Successfully bound to 0.0.0.0:8002");
      break;
    } else {
      SPDLOG_ERROR("Failed to open socket on port 8002. Will try again in 1 second. Message: {}", result.second);
      std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    }
  }

  // Always retain active warnings so they are sent when new clients connect.
  WebsocketServer::set_stomp_topic_retained("mqttmanager/warnings", true);

  // Subscribe to stomp topic that is used to dismiss errors/warnings
  WebsocketServer::attach_stomp_callback("mqttmanager/warnings/dismiss", &WebsocketServer::_stomp_dismiss_warning_callback);

  WebsocketServer::_server->disablePerMessageDeflate();
  WebsocketServer::_server->start();
  WebsocketServer::_server->wait();
}

void WebsocketServer::_websocket_message_callback(std::shared_ptr<ix::ConnectionState> connectionState, ix::WebSocket &webSocket, const ix::WebSocketMessagePtr &msg) {
  try {
    if (msg->type == ix::WebSocketMessageType::Open) {
      SPDLOG_DEBUG("Websocket connected. URL: {}.", msg->openInfo.uri);

      if (boost::algorithm::ends_with(msg->openInfo.uri, "/stomp")) {
        std::unique_lock<std::shared_mutex> lock_guard(WebsocketServer::_server_mutex);
        WebsocketServer::_connected_websockets_stomps.push_back(&webSocket);
      } else {
        SPDLOG_ERROR("Connected websocket does not end with /stomp. Unknown protocol. Will close socket.");
        webSocket.close();
      }
    } else if (msg->type == ix::WebSocketMessageType::Close) {
      {
        std::unique_lock<std::shared_mutex> lock_guard(WebsocketServer::_server_mutex);
        SPDLOG_DEBUG("Websocket closed. Code: {}, Reason: {}", msg->closeInfo.code, msg->closeInfo.reason);
        WebsocketServer::_connected_websockets_stomps.remove(&webSocket);

        for (auto &topic : WebsocketServer::_stomp_topics) {
          topic->unsubscribe(webSocket, "");
        }
      }

      StompLastWill last_will = {
          .topic = "",
          .message = "",
          .retained = false,
      };
      {
        std::shared_lock<std::shared_mutex> last_will_map_lock_guard(WebsocketServer::_last_will_map_mutex);
        if (WebsocketServer::_last_will_map.find(&webSocket) != WebsocketServer::_last_will_map.end()) {
          last_will = WebsocketServer::_last_will_map[&webSocket];
          WebsocketServer::_last_will_map.erase(&webSocket);
        }
      }

      if (!last_will.topic.empty()) {
        SPDLOG_DEBUG("Websocket had last will. Will send last will message on '{}' -> '{}'. Retained? {}", last_will.topic, last_will.message, last_will.retained ? "Yes" : "No");
        WebsocketServer::set_stomp_topic_retained(last_will.topic, last_will.retained);
        WebsocketServer::update_stomp_topic_value(last_will.topic, last_will.message);

        // Inform callbacks of last will message
        StompFrame last_will_frame;
        last_will_frame.headers["destination"] = last_will.topic;
        last_will_frame.body = last_will.message;
        WebsocketServer::_on_global_stomp_send_message_callbacks(last_will_frame);

        std::shared_lock<std::shared_mutex> lock_guard_callbacks(WebsocketServer::_on_stomp_send_message_callbacks_mutex);
        if (WebsocketServer::_on_stomp_send_message_callbacks.count(last_will_frame.headers["destination"]) > 0) [[likely]] {
          SPDLOG_DEBUG("Received STOMP SEND command for existing topic, setting topic '{}' to value '{}'", last_will_frame.headers["destination"], last_will_frame.body);
          WebsocketServer::_on_stomp_send_message_callbacks[last_will_frame.headers["destination"]](last_will_frame);
          return;
        }
      }
    } else if (msg->type == ix::WebSocketMessageType::Message) {
      if (std::find(WebsocketServer::_connected_websockets_stomps.begin(), WebsocketServer::_connected_websockets_stomps.end(), &webSocket) != WebsocketServer::_connected_websockets_stomps.end()) {
        // This is a STOMP heartbeat. Ignore it.
        if (msg->str.length() == 1 && *msg->str.data() == '\n') {
          return;
        }

        // STOMP connection
        std::string data = msg->str;
        std::optional<StompFrame> frame = WebsocketServer::decode_stomp_frame(data);

        if (frame.has_value()) {
          // Process STOMP frame

          if (frame->type == StompFrame::CONNECT) {
            // Client sent CONNECT frame, answer with CONNECTED frame if same protocol version can be negotiated
            if (frame->headers.find("accept-version") != frame->headers.end()) {
              SPDLOG_DEBUG("Got STOMP connection request, accepting request, sending CONNECTED");
              std::string accept_version_header = frame->headers["accept-version"];
              std::vector<std::string> accepted_versions;
              boost::split(accepted_versions, accept_version_header, boost::is_any_of(","));
              if (accepted_versions.empty()) {
                SPDLOG_WARN("Accepting websocket connection to /websocket/stomp even though accept-version header is empty. Assuming STOMP v1.2.");
              }

              // Check if both last_will_topic and last_will_message are present
              bool last_will_message_retained = false;
              StompLastWill last_will = {
                  .topic = "",
                  .message = "",
                  .retained = false,
              };
              if (frame->headers.find("last_will_topic") != frame->headers.end()) {
                last_will.topic = frame->headers["last_will_topic"];
              }

              if (frame->headers.find("last_will_message") != frame->headers.end()) {
                last_will.message = frame->headers["last_will_message"];
              }

              if (frame->headers.find("last_will_retained") != frame->headers.end()) {
                // Last will headers set.
                std::string last_will_retained = frame->headers["last_will_retained"];
                boost::algorithm::to_lower(last_will_retained);
                last_will.retained = last_will_retained.compare("true") == 0;
              }

              std::string heartbeat_header = "0,0";
              if (frame->headers.find("heart-beat") != frame->headers.end()) {
                heartbeat_header = frame->headers["heart-beat"];
              }
              std::vector<std::string> accepted_heartbeats;
              boost::split(accepted_heartbeats, heartbeat_header, boost::is_any_of(","));

              if (std::find(accepted_versions.begin(), accepted_versions.end(), "1.2") != accepted_versions.end() || accept_version_header.empty()) {
                // Generate UUID for this connection.
                boost::uuids::uuid uuid;
                {
                  std::lock_guard<std::mutex> uuid_lock(WebsocketServer::_uuid_generator_mutex);
                  uuid = WebsocketServer::_uuid_generator();
                }

                StompFrame connected_frame;
                connected_frame.type = StompFrame::CONNECTED;
                connected_frame.headers["session"] = boost::uuids::to_string(uuid);
                connected_frame.headers["version"] = "1.2";
                connected_frame.headers["server"] = "NSPanelManager";
                if (std::stoi(accepted_heartbeats[0]) != 0) {
                  connected_frame.headers["heart-beat"] = "0,1000";
                }

                WebsocketServer::send_stomp_frame(connected_frame, webSocket);

                if (last_will.topic.length() > 0) {
                  SPDLOG_INFO("Client requested last will message '{}' -> '{}' be sent on disconnect. Retained? {}", last_will.topic, last_will.message, last_will.retained ? "Yes" : "No");
                  std::unique_lock<std::shared_mutex> last_will_map_lock_guard(WebsocketServer::_last_will_map_mutex);
                  WebsocketServer::_last_will_map[&webSocket] = last_will;
                }
              } else {
                SPDLOG_ERROR("STOMP client tried to connect but no supported versions exists. MQTTManager supports version 1.2, client supports {}", accept_version_header);
                StompFrame error_frame;
                error_frame.type = StompFrame::ERROR;
                error_frame.headers["version"] = "1.2";
                error_frame.body = "Supported protocaol versions are 1.2";
                WebsocketServer::send_stomp_frame(error_frame, webSocket);
              }
            } else {
              SPDLOG_ERROR("Client did not specify supported versions!");
            }
          } else if (frame->type == StompFrame::SUBSCRIBE) {
            if (frame->headers.find("destination") == frame->headers.end()) {
              SPDLOG_ERROR("Got STOMP frame to subscribe to topic but not 'destination' was set!");
              return;
            } else if (frame->headers.find("id") == frame->headers.end()) {
              SPDLOG_ERROR("Got STOMP frame to subscribe to topic but not 'id' was set!");
              return;
            }

            SPDLOG_DEBUG("STOMP subscribing to topic {} (id: {})", frame->headers["destination"], frame->headers["id"]);
            std::shared_lock<std::shared_mutex> lock_guard(WebsocketServer::_server_mutex);
            for (auto &topic : WebsocketServer::_stomp_topics) {
              if (topic->get_name() == frame->headers["destination"]) {
                topic->subscribe(webSocket, frame->headers["id"]);
                return; // We found the topics and subscribed to it, nothing else to do.
              }
            }

            // Topic was not found, create topic and subscribe to it
            SPDLOG_WARN("STOMP Topic '{}' not found in call to subscribe. Will create topic.", frame->headers["destination"]);
            WebsocketServer::_stomp_topics.push_back(std::make_shared<StompTopic>(frame->headers["destination"], ""));
            WebsocketServer::_stomp_topics.back()->subscribe(webSocket, frame->headers["id"]);
          } else if (frame->type == StompFrame::UNSUBSCRIBE) {
            SPDLOG_DEBUG("STOMP subscription ID {} unsubscribing.", frame->headers["id"]);
            for (auto &topic : WebsocketServer::_stomp_topics) {
              if (topic->get_name() == frame->headers["destination"]) {
                std::shared_lock<std::shared_mutex> lock_guard(WebsocketServer::_server_mutex);
                topic->unsubscribe(webSocket, frame->headers["id"]);
                return; // We found the topics and unsubscribed from it, nothing else to do.
              }
            }
          } else if (frame->type == StompFrame::SEND) {
            SPDLOG_TRACE("Received STOMP SEND command for topic '{}', value '{}'", frame->headers["destination"], frame->body);

            // Only allow SEND commands to send to already define/existing topics.
            if (frame->headers.find("destination") == frame->headers.end()) [[unlikely]] {
              SPDLOG_WARN("Received a SEND STOMP frame but not destination header was set!");
              return;
            }

            SPDLOG_TRACE("Received STOMP SEND command for topic '{}', value '{}'", frame->headers["destination"], frame->body);

            WebsocketServer::_on_global_stomp_send_message_callbacks(*frame);
            std::shared_lock<std::shared_mutex> lock_guard_callbacks(WebsocketServer::_on_stomp_send_message_callbacks_mutex);
            if (WebsocketServer::_on_stomp_send_message_callbacks.count(frame->headers["destination"]) > 0) [[likely]] {
              SPDLOG_DEBUG("Received STOMP SEND command for existing topic, setting topic '{}' to value '{}'", frame->headers["destination"], frame->body);
              WebsocketServer::_on_stomp_send_message_callbacks[frame->headers["destination"]](frame.value());
              return;
            } else {
              if (!boost::algorithm::starts_with(frame->headers["destination"], "mqtt/")) { //  If the string starts with "mqtt/" it was ment for the global callback. Do not warn in case an attached callback does not exist.
                SPDLOG_WARN("Received STOMP SEND command for unknown topic. Will not publish, topic '{}', value '{}'", frame->headers["destination"], frame->body);
              }
            }
          } else {
            SPDLOG_WARN("Received unknown STOMP frame type {}.", static_cast<int>(frame->type));
          }
        } else {
          SPDLOG_ERROR("Failed to parse STOMP frame");
        }
      } else {
        SPDLOG_WARN("Received message from websocket that it's not registered among any protocol lists. Will close websocket.");
        webSocket.close();
      }
    } else {
      SPDLOG_ERROR("Unknown websocket packet type! Type: {}. Will close connection.", static_cast<int>(msg->type));
      webSocket.close();
    }
  } catch (std::exception ex) {
    SPDLOG_ERROR("Caught std::exception while processing websocket event. Exception: {}", ex.what());
  } catch (...) {
    SPDLOG_ERROR("Caught exception while processing WebSocket event.");
  }
}

void WebsocketServer::update_stomp_topic_value(std::string topic_name, std::string value) {
  SPDLOG_TRACE("Updating STOMP topic '{}' to value '{}'", topic_name, value);

  std::shared_lock<std::shared_mutex> lock_guard(WebsocketServer::_server_mutex);
  for (auto &topic : WebsocketServer::_stomp_topics) {
    if (topic->get_name().compare(topic_name) == 0) {
      topic->update_value(value);
      return;
    }
  }
}

void WebsocketServer::update_stomp_topic_value(std::string topic_name, nlohmann::json &value) {
  std::shared_lock<std::shared_mutex> lock_guard(WebsocketServer::_server_mutex);
  for (auto &topic : WebsocketServer::_stomp_topics) {
    if (topic->get_name().compare(topic_name) == 0) {
      topic->update_value(value);
      return;
    }
  }
}

void WebsocketServer::set_stomp_topic_retained(std::string topic_name, bool retained) {
  {
    std::shared_lock<std::shared_mutex> lock_guard(WebsocketServer::_server_mutex);
    SPDLOG_TRACE("Setting STOMP topic '{}' retained? {}", topic_name, retained ? "Yes" : "No");
    for (auto &topic : WebsocketServer::_stomp_topics) {
      if (topic->get_name().compare(topic_name) == 0) {
        topic->set_retained(retained);
        return;
      }
    }
  }

  // We didn't find topic, create it and set retained flag
  std::unique_lock<std::shared_mutex> lock_guard(WebsocketServer::_server_mutex);
  WebsocketServer::_stomp_topics.push_back(std::make_shared<StompTopic>(topic_name, ""));
  WebsocketServer::_stomp_topics.back()->set_retained(retained);
}

std::optional<StompFrame> WebsocketServer::decode_stomp_frame(std::string &data) {
  try {
    StompFrame frame;

    std::istringstream iss(data);
    std::string line;
    // Parse the STOMP frame and command, leave data
    while (std::getline(iss, line)) {
      if (line.empty()) {
        break;
      }
      size_t colon_pos = line.find(':');
      if (colon_pos != std::string::npos) {
        std::string key = line.substr(0, colon_pos);
        std::string value = line.substr(colon_pos + 1);
        boost::replace_all(value, "\\r", "\r");  // Replace escaped carriage return characters with actual carriage return characters
        boost::replace_all(value, "\\n", "\n");  // Replace escaped newline characters with actual newline characters
        boost::replace_all(value, "\\c", ":");   // Replace escaped colon characters with actual colon characters
        boost::replace_all(value, "\\\\", "\\"); // Replace escaped backslash characters with actual backslash characters
        // As per specification https://stomp.github.io/stomp-specification-1.2.html#Standard_Headers only the first header is used
        if (frame.headers.find(key) == frame.headers.end()) {
          frame.headers[key] = value;
        }
      } else {
        if (line.compare("CONNECT") == 0) {
          frame.type = StompFrame::CONNECT;
        } else if (line.compare("DISCONNECT") == 0) {
          frame.type = StompFrame::DISCONNECT;
        } else if (line.compare("SEND") == 0) {
          frame.type = StompFrame::SEND;
        } else if (line.compare("SUBSCRIBE") == 0) {
          frame.type = StompFrame::SUBSCRIBE;
        } else if (line.compare("UNSUBSCRIBE") == 0) {
          frame.type = StompFrame::UNSUBSCRIBE;
        } else if (line.compare("ACK") == 0) {
          frame.type = StompFrame::ACK;
        } else if (line.compare("NACK") == 0) {
          frame.type = StompFrame::NACK;
        } else if (line.compare("CONNECTED") == 0) {
          frame.type = StompFrame::CONNECTED;
        } else if (line.compare("MESSAGE") == 0) {
          frame.type = StompFrame::MESSAGE;
        } else if (line.compare("RECEIPT") == 0) {
          frame.type = StompFrame::RECEIPT;
        } else if (line.compare("ERROR") == 0) {
          frame.type = StompFrame::ERROR;
        }
      }
    }

    if (frame.headers.find("content-length") != frame.headers.end()) {
      int content_length = std::stoi(frame.headers["content-length"]);
      frame.body.resize(content_length);
      iss.read(frame.body.data(), content_length);
    } else {
      char data_byte;
      int count = 0;
      while ((data_byte = iss.get()) != '\0' && !iss.eof() && !iss.fail()) {
        frame.body.push_back(data_byte);

        count++;
        if (count > 100000) {
          SPDLOG_WARN("Possible infinite loop detected while decoding STOMP frame. Will stop reading and discard the frame.");
          return {};
        }
      }
    }
    return frame;
  } catch (...) {
    return {}; // Return an empty optional to indicate failure to decode STOMP frame
  }
}

void WebsocketServer::send_stomp_frame(StompFrame &frame, ix::WebSocket &websocket) {
  if (websocket.getReadyState() != ix::ReadyState::Open) {
    return;
  }

  std::string message;
  switch (frame.type) {
  case StompFrame::CONNECT:
    message = "CONNECT\n";
    break;
  case StompFrame::DISCONNECT:
    message = "DISCONNECT\n";
    break;
  case StompFrame::SEND:
    message = "SEND\n";
    break;
  case StompFrame::SUBSCRIBE:
    message = "SUBSCRIBE\n";
    break;
  case StompFrame::UNSUBSCRIBE:
    message = "UNSUBSCRIBE\n";
    break;
  case StompFrame::ACK:
    message = "ACK\n";
    break;
  case StompFrame::NACK:
    message = "NACK\n";
    break;

  case StompFrame::CONNECTED:
    message = "CONNECTED\n";
    break;
  case StompFrame::MESSAGE:
    message = "MESSAGE\n";
    break;
  case StompFrame::RECEIPT:
    message = "RECEIPT\n";
    break;
  case StompFrame::ERROR:
    message = "ERROR\n";
    break;
  }

  if (frame.body.length() > 0) {
    frame.headers["content-length"] = std::to_string(frame.body.length());
  }

  // TODO: Make content-type adjustable
  frame.headers["content-type"] = "text/plain";

  for (auto &header : frame.headers) {
    message.append(header.first);
    message.append(":");
    message.append(header.second);
    message.append("\n");
  }

  message.append("\n");
  message.append(frame.body);
  message.push_back('\0');
  message.push_back('\n');

  try {
    websocket.send(message);
  } catch (std::exception &ex) {
    SPDLOG_ERROR("Failed to send message over websocket. Error: {}", ex.what());
  }
}

void WebsocketServer::attach_message_callback(std::function<bool(std::string &message, std::string *response_buf)> callback) {
  WebsocketServer::_callbacks.push_back(callback);
}

void WebsocketServer::register_warning(ActiveWarningLevel level, std::string warning_text) {
  bool send_update = false;
  {
    bool found = false;
    std::unique_lock<std::shared_mutex> lock_guard(WebsocketServer::_active_warnings_mutex);
    for (auto &warning : WebsocketServer::_active_warnings) {
      if (warning.warning_text.compare(warning_text) == 0) {
        if (warning.level != level) {
          warning.level = level;
          send_update = true;
        }
        send_update = true;
        found = true;
        break;
      }
    }

    if (!found) {
      SPDLOG_DEBUG("Adding warning {}", warning_text);
      WebsocketServer::_active_warnings.push_back({level, warning_text});
      send_update = true;
    }
  }

  if (send_update) {
    WebsocketServer::_send_active_warnings();
  }
}

void WebsocketServer::remove_warning(std::string warning_text) {
  bool send_update = false;
  {
    std::lock_guard<std::shared_mutex> lock_guard(WebsocketServer::_active_warnings_mutex);
    auto it = WebsocketServer::_active_warnings.begin();
    while (it != WebsocketServer::_active_warnings.end()) {
      if (it->warning_text.compare(warning_text) == 0) {
        SPDLOG_DEBUG("Removing warning '{}'", warning_text);
        it = WebsocketServer::_active_warnings.erase(it);

        send_update = true;
        break;
      } else {
        ++it;
      }
    }
  }

  if (send_update) {
    WebsocketServer::_send_active_warnings();
  }
}

void WebsocketServer::_stomp_dismiss_warning_callback(StompFrame frame) {
  WebsocketServer::remove_warning(frame.body);
}

void WebsocketServer::_send_active_warnings() {
  std::shared_lock<std::shared_mutex> lock_guard(WebsocketServer::_active_warnings_mutex);
  SPDLOG_DEBUG("Broadcasting active warnings to all connected weboscket clients.");
  nlohmann::json base;
  base["warnings"] = nlohmann::json::array();
  for (auto &warning : WebsocketServer::_active_warnings) {
    SPDLOG_DEBUG("Sending warnings, found warning: {}", warning.warning_text);
    std::string warning_level_str = "unknown";
    switch (warning.level) {
    case WebsocketServer::ActiveWarningLevel::ERROR:
      warning_level_str = "error";
      break;
    case WebsocketServer::ActiveWarningLevel::WARNING:
      warning_level_str = "warning";
      break;
    case WebsocketServer::ActiveWarningLevel::INFO:
      warning_level_str = "info";
      break;
    case WebsocketServer::ActiveWarningLevel::DEBUG:
      warning_level_str = "debug";
      break;
    }
    base["warnings"].push_back({{"level", warning_level_str}, {"text", warning.warning_text}});
  }
  WebsocketServer::update_stomp_topic_value("mqttmanager/warnings", base);
}
