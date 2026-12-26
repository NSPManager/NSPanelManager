#include "fake_http_server.hpp"
#include "test_helpers.hpp"
#include <cover/openhab_cover.hpp>
#include <gtest/gtest.h>
#include <protobuf_nspanel_entity.pb.h>
#include <scenes/openhab_scene.hpp>
#include <set>
#include <switch/openhab_switch.hpp>
#include <thermostat/openhab_thermostat.hpp>

using nspm_test::django_cover_data;
using nspm_test::django_switch_data;
using nspm_test::FakeHttpServer;
using nspm_test::ScopedEntity;
using nspm_test::ScopedScene;
using nspm_test::thermostat_mode;

// An ItemStateChangedEvent as OpenHAB sends it over the websocket (the payload is a JSON string).
static std::string item_state_changed(const std::string &item, const std::string &type, const std::string &value) {
  return nlohmann::json({
                            {"type", "ItemStateChangedEvent"},
                            {"topic", "openhab/items/" + item + "/statechanged"},
                            {"payload", nlohmann::json({{"type", type}, {"value", value}, {"oldType", type}, {"oldValue", "NULL"}}).dump()},
                        })
      .dump();
}

// GET /rest/items/<item> as OpenHAB answers it.
static std::string rest_item(const std::string &item, const std::string &type, const std::string &state) {
  return nlohmann::json({{"name", item}, {"type", type}, {"state", state}, {"link", "http://openhab/rest/items/" + item}}).dump();
}

// The ItemCommandEvents sent to OpenHAB, as (item, parsed payload).
static std::vector<std::pair<std::string, nlohmann::json>> item_commands() {
  std::vector<std::pair<std::string, nlohmann::json>> commands;
  for (auto &message : OpenhabManager::test_take_sent_messages()) {
    if (message.value("type", "") == "ItemCommandEvent") {
      std::string topic = message["topic"];                       // openhab/items/<item>/command
      std::string item = topic.substr(14, topic.size() - 14 - 8); // Strip "openhab/items/" and "/command".
      commands.emplace_back(item, nlohmann::json::parse(std::string(message["payload"])));
    }
  }
  return commands;
}

// Points the OpenHAB REST API at a fake server for the length of each test.
class OpenhabTest : public nspm_test::SendCaptureTest {
protected:
  void SetUp() override {
    nspm_test::SendCaptureTest::SetUp();
    OpenhabManager::test_set_rest_api(server.address(), "test-token");
    MqttManagerConfig::set_setting_value(MQTT_MANAGER_SETTING::OPENHAB_ADDRESS, server.address());
    MqttManagerConfig::set_setting_value(MQTT_MANAGER_SETTING::OPENHAB_TOKEN, "test-token");
  }

  void TearDown() override {
    OpenhabManager::test_set_rest_api("", "");
    MqttManagerConfig::set_setting_value(MQTT_MANAGER_SETTING::OPENHAB_ADDRESS, "");
    MqttManagerConfig::set_setting_value(MQTT_MANAGER_SETTING::OPENHAB_TOKEN, "");
  }

  FakeHttpServer server;
};

// ---------------------------------------------------------------------------------------------
// Switches

class OpenhabSwitchStateTest : public OpenhabTest {};

TEST_F(OpenhabSwitchStateTest, fetches_the_initial_state_over_rest) {
  server.respond("/rest/items/Fan_Switch", rest_item("Fan_Switch", "Switch", "ON"));
  ScopedEntity row("switch", "Fan", django_switch_data("openhab", "", "Fan_Switch"));

  OpenhabSwitch fan(row.id);

  EXPECT_TRUE(fan.get_state());
  auto requests = server.requests();
  ASSERT_EQ(requests.size(), 1);
  EXPECT_EQ(requests[0].method, "GET");
  EXPECT_EQ(requests[0].path, "/rest/items/Fan_Switch");
  EXPECT_EQ(requests[0].headers["authorization"], "Bearer test-token");
}

TEST_F(OpenhabSwitchStateTest, follows_state_changes_from_openhab) {
  ScopedEntity row("switch", "Fan", django_switch_data("openhab", "", "Fan_Switch"));
  OpenhabSwitch fan(row.id);

  OpenhabManager::test_process_websocket_message(item_state_changed("Other_Switch", "OnOff", "ON"));
  EXPECT_FALSE(fan.get_state());

  OpenhabManager::test_process_websocket_message(item_state_changed("Fan_Switch", "OnOff", "ON"));
  EXPECT_TRUE(fan.get_state());
}

TEST_F(OpenhabSwitchStateTest, optimistic_mode_shows_the_new_state_immediately) {
  set_optimistic_mode(true);
  ScopedEntity row("switch", "Fan", django_switch_data("openhab", "", "Fan_Switch"));
  OpenhabSwitch fan(row.id);

  fan.turn_on(true);

  EXPECT_TRUE(fan.get_state());
}

TEST_F(OpenhabSwitchStateTest, non_optimistic_mode_waits_for_openhab) {
  set_optimistic_mode(false);
  ScopedEntity row("switch", "Fan", django_switch_data("openhab", "", "Fan_Switch"));
  OpenhabSwitch fan(row.id);

  fan.turn_on(true);
  EXPECT_FALSE(fan.get_state());

  OpenhabManager::test_process_websocket_message(item_state_changed("Fan_Switch", "OnOff", "ON"));
  EXPECT_TRUE(fan.get_state());
}

// ---------------------------------------------------------------------------------------------
// Covers (OpenHAB Rollershutter items)

class OpenhabCoverTest : public OpenhabTest {
protected:
  void create_cover(const std::string &initial_state = "0") {
    server.respond("/rest/items/LivingRoom_Shutter", rest_item("LivingRoom_Shutter", "Rollershutter", initial_state));
    row = std::make_unique<ScopedEntity>("cover", "Living room shutter", django_cover_data("openhab", "", "LivingRoom_Shutter"));
    cover = std::make_unique<OpenhabCover>(row->id);
  }

  // A blind with a separate item for the slats' tilt.
  void create_cover_with_tilt(const std::string &initial_state = "0", const std::string &initial_tilt = "0") {
    server.respond("/rest/items/LivingRoom_Shutter", rest_item("LivingRoom_Shutter", "Rollershutter", initial_state));
    server.respond("/rest/items/LivingRoom_Tilt", rest_item("LivingRoom_Tilt", "Dimmer", initial_tilt));
    row = std::make_unique<ScopedEntity>("cover", "Living room shutter", django_cover_data("openhab", "", "LivingRoom_Shutter", "LivingRoom_Tilt"));
    cover = std::make_unique<OpenhabCover>(row->id);
  }

  void change_entity_data(const nlohmann::json &entity_data) {
    auto db_row = database_manager::database.get<database_manager::Entity>(row->id);
    db_row.set_entity_data_json(entity_data);
    database_manager::database.update(db_row);
  }

  void TearDown() override {
    cover.reset();
    row.reset();
    OpenhabTest::TearDown();
  }

  std::optional<NSPanelEntityState_Cover> last_published_state() {
    auto messages = nspm_test::mqtt_published_to(cover->get_mqtt_state_topic());
    if (messages.empty()) {
      return std::nullopt;
    }
    NSPanelEntityState state;
    EXPECT_TRUE(state.ParseFromString(messages.back().payload));
    return state.cover();
  }

  std::unique_ptr<ScopedEntity> row;
  std::unique_ptr<OpenhabCover> cover;
};

TEST_F(OpenhabCoverTest, fetches_initial_state_over_rest_and_inverts_the_position) {
  create_cover("25");

  EXPECT_EQ(cover->get_type(), MQTT_MANAGER_ENTITY_TYPE::COVER);
  EXPECT_EQ(cover->get_controller(), MQTT_MANAGER_ENTITY_CONTROLLER::OPENHAB);
  EXPECT_TRUE(cover->has_position());
  EXPECT_EQ(cover->get_position(), 75);
  EXPECT_TRUE(cover->can_open());
  EXPECT_TRUE(cover->can_close());
  EXPECT_TRUE(cover->can_stop());
  EXPECT_TRUE(cover->can_set_position());

  auto state = last_published_state();
  ASSERT_TRUE(state.has_value());
  EXPECT_EQ(state->state(), NSPanelEntityState_Cover_CoverState_OPEN);
  EXPECT_EQ(state->position(), 75);
}

TEST_F(OpenhabCoverTest, follows_state_changes_from_openhab) {
  create_cover("0");
  last_published_state();

  OpenhabManager::test_process_websocket_message(item_state_changed("LivingRoom_Shutter", "Percent", "100"));

  auto state = last_published_state();
  ASSERT_TRUE(state.has_value());
  EXPECT_EQ(state->state(), NSPanelEntityState_Cover_CoverState_CLOSED);
  EXPECT_EQ(state->position(), 0);
}

TEST_F(OpenhabCoverTest, null_state_becomes_unavailable) {
  create_cover("0");

  OpenhabManager::test_process_websocket_message(item_state_changed("LivingRoom_Shutter", "Percent", "NULL"));

  auto state = last_published_state();
  ASSERT_TRUE(state.has_value());
  EXPECT_EQ(state->state(), NSPanelEntityState_Cover_CoverState_UNAVAILABLE);
  EXPECT_FALSE(state->has_position());
}

TEST_F(OpenhabCoverTest, commands_use_rollershutter_percent_and_stop) {
  create_cover("0");
  item_commands(); // Drop the initial REST request's side effects, if any.

  cover->open();
  cover->close();
  cover->stop();
  cover->set_position(25);

  auto commands = item_commands();
  ASSERT_EQ(commands.size(), 4);
  EXPECT_EQ(commands[0], std::make_pair(std::string("LivingRoom_Shutter"), nlohmann::json({{"type", "UpDown"}, {"value", "UP"}})));
  EXPECT_EQ(commands[1], std::make_pair(std::string("LivingRoom_Shutter"), nlohmann::json({{"type", "UpDown"}, {"value", "DOWN"}})));
  EXPECT_EQ(commands[2], std::make_pair(std::string("LivingRoom_Shutter"), nlohmann::json({{"type", "StopMove"}, {"value", "STOP"}})));
  EXPECT_EQ(commands[3], std::make_pair(std::string("LivingRoom_Shutter"), nlohmann::json({{"type", "Percent"}, {"value", "75"}})));
}

TEST_F(OpenhabCoverTest, ignores_state_changes_for_other_items) {
  create_cover("0");
  last_published_state();

  OpenhabManager::test_process_websocket_message(item_state_changed("Other_Shutter", "Percent", "100"));

  EXPECT_FALSE(last_published_state().has_value());
}

// The tilt item saved by the settings form was never read, and the tilt callback only listened to
// the position item and updated the position, so OpenHAB covers never had a tilt.
TEST_F(OpenhabCoverTest, loads_the_tilt_item_and_fetches_its_state_over_rest) {
  create_cover_with_tilt("25", "30");

  EXPECT_TRUE(cover->has_tilt_position());
  EXPECT_EQ(cover->get_tilt_position(), 70);
  EXPECT_EQ(cover->get_position(), 75);

  auto state = last_published_state();
  ASSERT_TRUE(state.has_value());
  EXPECT_TRUE(state->can_open_tilt());
  EXPECT_TRUE(state->can_close_tilt());
  EXPECT_TRUE(state->can_stop_tilt());
  EXPECT_TRUE(state->can_set_tilt_position());
  EXPECT_TRUE(state->can_set_position());
  EXPECT_EQ(state->tilt_position(), 70);
}

TEST_F(OpenhabCoverTest, a_cover_without_a_tilt_item_has_no_tilt) {
  create_cover("0");

  auto state = last_published_state();
  ASSERT_TRUE(state.has_value());
  EXPECT_FALSE(state->can_open_tilt());
  EXPECT_FALSE(state->can_stop_tilt());
  EXPECT_FALSE(state->can_set_tilt_position());
  EXPECT_FALSE(state->has_tilt_position());
}

TEST_F(OpenhabCoverTest, tilt_state_changes_update_only_the_tilt) {
  create_cover_with_tilt("25", "0");
  last_published_state();

  OpenhabManager::test_process_websocket_message(item_state_changed("LivingRoom_Tilt", "Percent", "60"));

  auto state = last_published_state();
  ASSERT_TRUE(state.has_value());
  EXPECT_EQ(state->tilt_position(), 40);
  EXPECT_EQ(state->position(), 75);
}

TEST_F(OpenhabCoverTest, tilt_commands_go_to_the_tilt_item) {
  create_cover_with_tilt();
  item_commands();

  cover->open_tilt();
  cover->stop_tilt();
  cover->set_tilt_position(25);

  auto commands = item_commands();
  ASSERT_EQ(commands.size(), 3);
  EXPECT_EQ(commands[0], std::make_pair(std::string("LivingRoom_Tilt"), nlohmann::json({{"type", "UpDown"}, {"value", "UP"}})));
  EXPECT_EQ(commands[1], std::make_pair(std::string("LivingRoom_Tilt"), nlohmann::json({{"type", "StopMove"}, {"value", "STOP"}})));
  EXPECT_EQ(commands[2], std::make_pair(std::string("LivingRoom_Tilt"), nlohmann::json({{"type", "Percent"}, {"value", "75"}})));
}

TEST_F(OpenhabCoverTest, an_undefined_tilt_keeps_the_cover_available) {
  create_cover_with_tilt("25", "30");

  OpenhabManager::test_process_websocket_message(item_state_changed("LivingRoom_Tilt", "UnDef", "NULL"));

  auto state = last_published_state();
  ASSERT_TRUE(state.has_value());
  EXPECT_EQ(state->state(), NSPanelEntityState_Cover_CoverState_OPEN);
  EXPECT_FALSE(state->has_tilt_position());
  EXPECT_TRUE(state->has_position());
}

// reload_config() attached the tilt callback to a new position item, so the position stopped updating.
TEST_F(OpenhabCoverTest, reload_config_follows_a_new_position_item) {
  create_cover("0");
  server.respond("/rest/items/Kitchen_Shutter", rest_item("Kitchen_Shutter", "Rollershutter", "0"));
  change_entity_data(django_cover_data("openhab", "", "Kitchen_Shutter"));
  cover->reload_config();
  last_published_state();

  OpenhabManager::test_process_websocket_message(item_state_changed("Kitchen_Shutter", "Percent", "100"));

  auto state = last_published_state();
  ASSERT_TRUE(state.has_value());
  EXPECT_EQ(state->position(), 0);
  EXPECT_EQ(state->state(), NSPanelEntityState_Cover_CoverState_CLOSED);
}

TEST_F(OpenhabCoverTest, reload_config_adds_and_removes_the_tilt) {
  create_cover("0");
  server.respond("/rest/items/LivingRoom_Tilt", rest_item("LivingRoom_Tilt", "Dimmer", "20"));

  change_entity_data(django_cover_data("openhab", "", "LivingRoom_Shutter", "LivingRoom_Tilt"));
  cover->reload_config();
  auto state = last_published_state();
  ASSERT_TRUE(state.has_value());
  EXPECT_TRUE(state->can_set_tilt_position());
  EXPECT_EQ(state->tilt_position(), 80);

  change_entity_data(django_cover_data("openhab", "", "LivingRoom_Shutter"));
  cover->reload_config();
  state = last_published_state();
  ASSERT_TRUE(state.has_value());
  EXPECT_FALSE(state->can_open_tilt());
  EXPECT_FALSE(state->can_set_tilt_position());

  // The old tilt item is no longer followed.
  OpenhabManager::test_process_websocket_message(item_state_changed("LivingRoom_Tilt", "Percent", "0"));
  EXPECT_FALSE(cover->has_tilt_position());
}

// ---------------------------------------------------------------------------------------------
// Scenes (OpenHAB rules, run over REST)

class OpenhabSceneTest : public OpenhabTest {};

TEST_F(OpenhabSceneTest, loads_config_from_database) {
  ScopedScene row("openhab", "Movie time", "movie_rule", 3, 6, 2);

  OpenhabScene scene(row.id);

  EXPECT_EQ(scene.get_name(), "Movie time");
  EXPECT_EQ(scene.get_entity_page_id(), 6);
  EXPECT_EQ(scene.get_entity_page_slot(), 2);
  EXPECT_FALSE(scene.is_global());
  EXPECT_FALSE(scene.can_save());
  EXPECT_EQ(scene.get_controller(), MQTT_MANAGER_ENTITY_CONTROLLER::OPENHAB);
}

TEST_F(OpenhabSceneTest, activating_runs_the_rule) {
  server.respond("/rest/rules/movie_rule/runnow", "");
  ScopedScene row("openhab", "Movie time", "movie_rule", std::nullopt);
  OpenhabScene scene(row.id);

  scene.activate();

  auto requests = server.requests();
  ASSERT_EQ(requests.size(), 1);
  EXPECT_EQ(requests[0].method, "POST");
  EXPECT_EQ(requests[0].path, "/rest/rules/movie_rule/runnow");
  EXPECT_TRUE(OpenhabManager::test_take_sent_messages().empty());
}

// activate() used to build the Authorization header with fmt::format(...).c_str() on a temporary, so
// the header list held a dangling pointer and sent whatever that memory held by then.
TEST_F(OpenhabSceneTest, activating_sends_the_token) {
  server.respond("/rest/rules/movie_rule/runnow", "");
  ScopedScene row("openhab", "Movie time", "movie_rule", std::nullopt);
  OpenhabScene scene(row.id);

  scene.activate();

  auto requests = server.requests();
  ASSERT_EQ(requests.size(), 1);
  EXPECT_EQ(requests[0].headers["authorization"], "Bearer test-token");
}

// ---------------------------------------------------------------------------------------------
// Thermostats

// entity_data for an OpenHAB thermostat exactly as web/rest.py put_thermostat_entity() stores it.
static nlohmann::json django_openhab_thermostat_data() {
  return {
      {"controller", "openhab"},
      {"fan_modes", nlohmann::json::array({thermostat_mode("auto", "Auto"), thermostat_mode("high", "High")})},
      {"hvac_modes", nlohmann::json::array({thermostat_mode("off", "Off"), thermostat_mode("heat", "Heat")})},
      {"preset_modes", nlohmann::json::array({thermostat_mode("home", "Home"), thermostat_mode("away", "Away")})},
      {"swing_modes", nlohmann::json::array({thermostat_mode("off", "Off"), thermostat_mode("on", "On")})},
      {"swingh_modes", nlohmann::json::array({thermostat_mode("off", "Off"), thermostat_mode("on", "On")})},
      {"use_current_temperature", true},
      {"home_assistant_name", ""},
      {"openhab_fan_mode_item", "HP_Fan"},
      {"openhab_hvac_mode_item", "HP_Mode"},
      {"openhab_preset_mode_item", "HP_Preset"},
      {"openhab_swing_mode_item", "HP_Swing"},
      {"openhab_swingh_mode_item", "HP_SwingH"},
      {"openhab_temperature_item", "HP_Target"},
      {"openhab_current_temperature_item", "HP_Current"},
      {"step_size", 0.5},
  };
}

class OpenhabThermostatTest : public OpenhabTest {
protected:
  void create_thermostat() {
    row = std::make_unique<ScopedEntity>("thermostat", "Heat pump", django_openhab_thermostat_data(), 2, 8, 1);
    thermostat = std::make_unique<OpenhabThermostat>(row->id);
  }

  void TearDown() override {
    thermostat.reset();
    row.reset();
    OpenhabTest::TearDown();
  }

  // The last state published for the NSPanels since the previous call.
  std::optional<NSPanelEntityState_Thermostat> last_published_state() {
    auto messages = nspm_test::mqtt_published_to(thermostat->get_mqtt_state_topic());
    if (messages.empty()) {
      return std::nullopt;
    }
    NSPanelEntityState state;
    EXPECT_TRUE(state.ParseFromString(messages.back().payload));
    return state.thermostat();
  }

  std::unique_ptr<ScopedEntity> row;
  std::unique_ptr<OpenhabThermostat> thermostat;
};

TEST_F(OpenhabThermostatTest, set_temperature_commands_the_target_item) {
  create_thermostat();

  thermostat->set_temperature(21.5);

  auto commands = item_commands();
  ASSERT_EQ(commands.size(), 1);
  EXPECT_EQ(commands[0].first, "HP_Target");
  EXPECT_EQ(commands[0].second, nlohmann::json({{"type", "Decimal"}, {"value", 21.5}}));
}

TEST_F(OpenhabThermostatTest, set_fan_mode_commands_the_fan_item) {
  create_thermostat();

  thermostat->set_fan_mode("high");

  auto commands = item_commands();
  ASSERT_EQ(commands.size(), 1);
  EXPECT_EQ(commands[0].first, "HP_Fan");
  EXPECT_EQ(commands[0].second, nlohmann::json({{"type", "String"}, {"value", "high"}}));
}

TEST_F(OpenhabThermostatTest, set_mode_commands_the_hvac_item) {
  create_thermostat();

  thermostat->set_mode("heat");

  auto commands = item_commands();
  ASSERT_EQ(commands.size(), 1);
  EXPECT_EQ(commands[0].first, "HP_Mode");
  EXPECT_EQ(commands[0].second, nlohmann::json({{"type", "String"}, {"value", "heat"}}));
}

TEST_F(OpenhabThermostatTest, follows_target_temperature_and_mode_from_openhab) {
  create_thermostat();

  OpenhabManager::test_process_websocket_message(item_state_changed("HP_Target", "Decimal", "22.5"));
  OpenhabManager::test_process_websocket_message(item_state_changed("HP_Mode", "String", "heat"));
  OpenhabManager::test_process_websocket_message(item_state_changed("HP_Fan", "String", "high"));

  EXPECT_FLOAT_EQ(thermostat->get_temperature(), 22.5);
  EXPECT_EQ(thermostat->get_mode().value, "heat");
  EXPECT_EQ(thermostat->get_fan_mode().value, "high");
}

TEST_F(OpenhabThermostatTest, fetches_the_initial_mode_over_rest) {
  server.respond("/rest/items/HP_Mode", rest_item("HP_Mode", "String", "heat"));

  create_thermostat();

  EXPECT_EQ(thermostat->get_mode().value, "heat");
}

// #386: the initial target temperature fetched over REST was rounded to a whole degree, so 21.5 showed as 22.
TEST_F(OpenhabThermostatTest, fetches_the_initial_target_temperature_over_rest) {
  server.respond("/rest/items/HP_Target", rest_item("HP_Target", "Number", "21.5"));

  create_thermostat();

  EXPECT_FLOAT_EQ(thermostat->get_temperature(), 21.5);
}

// Options were always commanded with type "String", which OpenHAB rejects for Number items (an air heater with numbered
// fan levels, for example). The item's type comes from the initial REST fetch or from its state events.
static nlohmann::json numbered_fan_and_mode_data() {
  nlohmann::json data = django_openhab_thermostat_data();
  data["fan_modes"] = nlohmann::json::array({thermostat_mode("1", "Low"), thermostat_mode("2", "High")});
  data["hvac_modes"] = nlohmann::json::array({thermostat_mode("0", "Off"), thermostat_mode("1", "Heat")});
  return data;
}

TEST_F(OpenhabThermostatTest, commands_a_number_item_fetched_over_rest_as_decimal) {
  server.respond("/rest/items/HP_Fan", rest_item("HP_Fan", "Number", "1"));
  row = std::make_unique<ScopedEntity>("thermostat", "Air heater", numbered_fan_and_mode_data(), 2, 8, 1);
  thermostat = std::make_unique<OpenhabThermostat>(row->id);

  thermostat->set_fan_mode("2");

  auto commands = item_commands();
  ASSERT_EQ(commands.size(), 1);
  EXPECT_EQ(commands[0].first, "HP_Fan");
  EXPECT_EQ(commands[0].second, nlohmann::json({{"type", "Decimal"}, {"value", "2"}}));
}

TEST_F(OpenhabThermostatTest, commands_a_number_item_seen_in_a_state_event_as_decimal) {
  row = std::make_unique<ScopedEntity>("thermostat", "Air heater", numbered_fan_and_mode_data(), 2, 8, 1);
  thermostat = std::make_unique<OpenhabThermostat>(row->id);
  OpenhabManager::test_process_websocket_message(item_state_changed("HP_Mode", "Decimal", "0"));
  item_commands();

  thermostat->set_mode("1");

  auto commands = item_commands();
  ASSERT_EQ(commands.size(), 1);
  EXPECT_EQ(commands[0].first, "HP_Mode");
  EXPECT_EQ(commands[0].second, nlohmann::json({{"type", "Decimal"}, {"value", "1"}}));
}

// A Number item going NULL/UNDEF reports the state type "UnDef": that says nothing about the item, so keep Decimal.
TEST_F(OpenhabThermostatTest, keeps_decimal_when_a_number_item_becomes_undefined) {
  server.respond("/rest/items/HP_Fan", rest_item("HP_Fan", "Number", "1"));
  row = std::make_unique<ScopedEntity>("thermostat", "Air heater", numbered_fan_and_mode_data(), 2, 8, 1);
  thermostat = std::make_unique<OpenhabThermostat>(row->id);
  OpenhabManager::test_process_websocket_message(item_state_changed("HP_Fan", "UnDef", "UNDEF"));

  thermostat->set_fan_mode("2");

  auto commands = item_commands();
  ASSERT_EQ(commands.size(), 1);
  EXPECT_EQ(commands[0].second["type"], "Decimal");
}

TEST_F(OpenhabThermostatTest, commands_a_string_item_fetched_over_rest_as_string) {
  server.respond("/rest/items/HP_Fan", rest_item("HP_Fan", "String", "auto"));
  create_thermostat();

  thermostat->set_fan_mode("high");

  auto commands = item_commands();
  ASSERT_EQ(commands.size(), 1);
  EXPECT_EQ(commands[0].second, nlohmann::json({{"type", "String"}, {"value", "high"}}));
}

// The React UI stores openhab_preset_mode_item, openhab_swing_mode_item and openhab_swingh_mode_item, but only the
// names the older settings form used were read, so presets and swing modes were commanded on "openhab/items//command".
TEST_F(OpenhabThermostatTest, set_preset_and_swing_command_their_items) {
  create_thermostat();

  thermostat->set_preset("away");
  thermostat->set_swing_mode("on");
  thermostat->set_swing_horizontal_mode("on");

  // Without optimistic mode each call also re-sends the earlier changes OpenHAB hasn't confirmed yet, so check which
  // items were commanded rather than how often.
  std::set<std::string> items;
  for (const auto &command : item_commands()) {
    items.insert(command.first);
  }
  EXPECT_EQ(items, (std::set<std::string>{"HP_Preset", "HP_Swing", "HP_SwingH"}));
}

// The initial preset fetched over REST was also compared with the current HVAC mode instead of the current preset,
// and the horizontal swing fetch checked the vertical swing item's name.
TEST_F(OpenhabThermostatTest, fetches_the_initial_preset_and_swing_over_rest) {
  server.respond("/rest/items/HP_Preset", rest_item("HP_Preset", "String", "away"));
  server.respond("/rest/items/HP_Swing", rest_item("HP_Swing", "String", "on"));
  server.respond("/rest/items/HP_SwingH", rest_item("HP_SwingH", "String", "on"));

  create_thermostat();

  EXPECT_EQ(thermostat->get_preset().value, "away");
  EXPECT_EQ(thermostat->get_swing_mode().value, "on");
  EXPECT_EQ(thermostat->get_swing_horizontal_mode().value, "on");
}

// #386: the current temperature item was never observed, its callback compared events against the target temperature
// item, and the reading was never marked available, so the panels showed 0.0°.
TEST_F(OpenhabThermostatTest, publishes_the_current_temperature_from_openhab) {
  create_thermostat();
  last_published_state();

  OpenhabManager::test_process_websocket_message(item_state_changed("HP_Current", "Decimal", "19.5"));

  auto state = last_published_state();
  ASSERT_TRUE(state.has_value());
  EXPECT_TRUE(state->has_current_temperature());
  EXPECT_FLOAT_EQ(state->current_temperature(), 19.5);
}

// #386: the current temperature is also fetched over REST when the thermostat loads. That fetch read the wrong field.
TEST_F(OpenhabThermostatTest, fetches_the_initial_current_temperature_over_rest) {
  server.respond("/rest/items/HP_Current", rest_item("HP_Current", "Number", "19.5"));

  create_thermostat();

  auto state = last_published_state();
  ASSERT_TRUE(state.has_value());
  EXPECT_TRUE(state->has_current_temperature());
  EXPECT_FLOAT_EQ(state->current_temperature(), 19.5);
}

// Thermostats saved by the older settings form have the original item names, without "_mode".
TEST_F(OpenhabThermostatTest, reads_preset_and_swing_items_saved_by_the_older_settings_form) {
  auto data = django_openhab_thermostat_data();
  for (const std::string kind : {"preset", "swing", "swingh"}) {
    data.erase("openhab_" + kind + "_mode_item");
  }
  data["openhab_preset_item"] = "Old_Preset";
  data["openhab_swing_item"] = "Old_Swing";
  data["openhab_swingh_item"] = "Old_SwingH";
  row = std::make_unique<ScopedEntity>("thermostat", "Heat pump", data, 2, 8, 1);
  thermostat = std::make_unique<OpenhabThermostat>(row->id);

  thermostat->set_preset("away");
  thermostat->set_swing_mode("on");
  thermostat->set_swing_horizontal_mode("on");

  // Without optimistic mode each call also re-sends the earlier changes OpenHAB hasn't confirmed yet, so check which
  // items were commanded rather than how often.
  std::set<std::string> items;
  for (const auto &command : item_commands()) {
    items.insert(command.first);
  }
  EXPECT_EQ(items, (std::set<std::string>{"Old_Preset", "Old_Swing", "Old_SwingH"}));
}

// The callbacks read the item from the topic before checking it had one. OpenhabManager already drops such topics, so
// this only guards the callbacks themselves.
TEST_F(OpenhabThermostatTest, callbacks_ignore_a_topic_without_an_item) {
  create_thermostat();
  float temperature_before = thermostat->get_temperature();
  auto event = nlohmann::json::parse(item_state_changed("HP_Target", "Decimal", "25"));
  event["topic"] = "openhab/items";

  thermostat->openhab_target_temperature_event_callback(event);
  thermostat->openhab_current_temperature_event_callback(event);
  thermostat->openhab_fan_mode_event_callback(event);
  thermostat->openhab_mode_event_callback(event);
  thermostat->openhab_preset_event_callback(event);
  thermostat->openhab_swing_event_callback(event);
  thermostat->openhab_swingh_event_callback(event);

  EXPECT_FLOAT_EQ(thermostat->get_temperature(), temperature_before);
}
