#include "elevsafe/websocket_message.h"
#include "websocket_mock_scenarios.h"

#include <nlohmann/json.hpp>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace
{
    void expect(bool value, const char* text) { if (!value) throw std::runtime_error(text); }
}

int main()
{
    try
    {
        using Json = nlohmann::json;
        auto json = Json::parse(elevsafe::mockSnapshot());
        expect(elevsafe::isSnapshot(json.dump()), "mock snapshot must be valid");
        expect(json.size() == 5 && json["passengers"][0]["label"] == "MOCK Passenger #1", "mock format mismatch");
        expect(json["timestamp_us"] == 0 && !json.contains("alert"), "v6 initial timestamp/fields mismatch");
        std::uint64_t previousUs = 0;
        for (const auto& scenario : elevsafe::test::mockScenarios())
        {
            expect(elevsafe::isSnapshot(scenario.snapshot.dump()), scenario.name);
            const auto elapsedUs = scenario.snapshot["timestamp_us"].get<std::uint64_t>();
            expect(elapsedUs == 0 || elapsedUs > previousUs, "scenario time must advance");
            previousUs = elapsedUs;
            std::cout << "mock scenario valid: " << scenario.name << '\n';
        }
        for (const auto value : {std::uint64_t{9382050}, std::numeric_limits<std::uint64_t>::max()})
        {
            const auto timed = Json::parse(elevsafe::mockSnapshot(value));
            expect(timed["timestamp_us"].get<std::uint64_t>() == value, "timestamp integer precision lost");
            expect(elevsafe::isSnapshot(timed.dump()), "valid elapsed timestamp rejected");
            expect(timed["timestamp"] == json["timestamp"], "fixed mock timestamp changed");
        }
        auto invalid = json;
        invalid.erase("timestamp");
        expect(!elevsafe::isSnapshot(invalid.dump()), "missing timestamp string accepted");
        for (const auto& value : Json::array({0, nullptr, true, Json::array(), Json::object()}))
        {
            invalid = json;
            invalid["timestamp"] = value;
            expect(!elevsafe::isSnapshot(invalid.dump()), "non-string timestamp accepted");
        }
        invalid = json;
        invalid.erase("timestamp_us");
        expect(!elevsafe::isSnapshot(invalid.dump()), "missing v6 timestamp accepted");
        for (const auto& value : Json::array({-1, 0.5, 1.0, "100000", nullptr, true}))
        {
            invalid = json;
            invalid["timestamp_us"] = value;
            expect(!elevsafe::isSnapshot(invalid.dump()), "invalid elapsed timestamp accepted");
        }
        invalid = json;
        invalid["alert"] = true;
        expect(!elevsafe::isSnapshot(invalid.dump()), "separate alert field accepted");
        json["passengers"][0].erase("label");
        expect(elevsafe::isSnapshot(json.dump()), "label must be optional");
        const auto withLost = [&](const Json& fields) {
            auto copy = Json::parse(elevsafe::mockSnapshot()); // Preserve the existing optional label.
            copy["passengers"][0].update(fields);
            return copy.dump();
        };
        for (const auto alpha : {0.0, 0.58, 1.0})
            expect(elevsafe::isSnapshot(withLost({{"lost",true},{"display_alpha",alpha}})), "valid LOST rejected");
        for (const auto& fields : Json::array({
            Json{{"lost",true}}, Json{{"display_alpha",0.5}}, Json{{"lost",false},{"display_alpha",0.5}},
            Json{{"lost",1},{"display_alpha",0.5}}, Json{{"lost",true},{"display_alpha","0.5"}},
            Json{{"lost",true},{"display_alpha",nullptr}}, Json{{"lost",true},{"display_alpha",-0.1}},
            Json{{"lost",true},{"display_alpha",1.1}}, Json{{"lost",true},{"display_alpha",0.5},{"extra",1}}
        }))
            expect(!elevsafe::isSnapshot(withLost(fields)), "invalid LOST accepted");
        json["passengers"][0]["x"] = "NaN";
        expect(!elevsafe::isSnapshot(json.dump()), "non-numeric coordinate accepted");
        json["passengers"][0]["x"] = nullptr;
        expect(!elevsafe::isSnapshot(json.dump()), "non-finite/null coordinate accepted");
        json["passengers"] = Json::array();
        expect(elevsafe::isSnapshot(json.dump()), "empty snapshot must be valid");
        for (const auto* state : {"OPEN", "CLOSED", "OPENING", "CLOSING", "UNKNOWN"})
        {
            json["door_state"] = state;
            json["door_command"] = nullptr;
            const auto wire = json.dump();
            expect(elevsafe::isSnapshot(wire), "valid v7 door state rejected");
            expect(Json::parse(wire)["door_state"] == state && json.size() == 5,
                "door state/fields changed on round trip");
        }
        for (const auto& state : Json::array({"unknown", "INVALID", "", nullptr, 0, true}))
        {
            invalid = json;
            invalid["door_state"] = state;
            expect(!elevsafe::isSnapshot(invalid.dump()), "invalid door state accepted");
        }
        auto v8 = json;
        for (const auto* state : {"OPEN", "CLOSED", "OPENING", "CLOSING", "UNKNOWN"})
        {
            v8["measured_door_state"] = state;
            expect(elevsafe::isSnapshot(v8.dump()), "valid measured door state rejected");
        }
        for (const auto& value : Json::array({nullptr, 0, true, Json::array(), Json::object(), "AUTO", "closed"}))
        {
            v8["measured_door_state"] = value;
            expect(!elevsafe::isSnapshot(v8.dump()), "invalid measured door state accepted");
        }
        v8["measured_door_state"] = "CLOSED";
        for (const auto* key : {"timestamp", "timestamp_us", "door_state", "door_command", "passengers"})
        {
            invalid = v8;
            invalid.erase(key);
            expect(!elevsafe::isSnapshot(invalid.dump()), "v8 accepted a missing required field");
        }
        v8["extra"] = true;
        expect(!elevsafe::isSnapshot(v8.dump()), "v8 accepted an unknown field");
        expect(!elevsafe::isSnapshot("{\"timestamp\":1e9999}"), "overflowing JSON number accepted");
        expect(elevsafe::isNullDoorRequest("{\"door_command\":null}"), "valid null rejected");
        for (const auto* text : {"null", "{}", "[]", "{", "{\"door_command\":false}",
            "{\"door_command\":0}", "{\"door_command\":{}}", "{\"door_command\":\"AUTO\"}",
            "{\"door_command\":null,\"extra\":true}", "{\"door_command\":\"OPEN\"}"})
            expect(!elevsafe::isNullDoorRequest(text), "invalid no-op accepted");
        for (const auto* command : {"OPEN", "HOLD", "CLOSE"})
        {
            const auto parsed = elevsafe::parseDoorRequest(Json({{"door_command", command}}).dump());
            expect(parsed.has_value(), "valid command rejected");
            expect(*parsed == command, "command changed");
        }
        for (const auto* text : {"{", "[]", "null", "{}", "{\"door_command\":null}",
            "{\"door_command\":\"AUTO\"}", "{\"door_command\":\"OPEN\",\"execute\":true}"})
            expect(!elevsafe::parseDoorRequest(text).has_value(), "invalid command accepted");
    }
    catch (const std::exception& error)
    {
        std::cerr << "websocket_message_test failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "websocket_message_test passed\n";
}
