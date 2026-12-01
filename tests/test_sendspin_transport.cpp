// Transport policy: which request names are accepted and which controller
// command each becomes for a given server state. Pure logic; no SDK.
#include "transport.h"

#include <cstdio>
#include <string>

using namespace libreecho::sendspin;

static int g_failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { std::fprintf(stderr, "FAIL: %s\n", msg); ++g_failures; } } while (0)

static bool becomes(TransportAction action, const TransportState& state, TransportCommand want) {
    const TransportDecision d = decide_transport(action, state);
    return d.command && *d.command == want && d.error == nullptr;
}
static bool refused(TransportAction action, const TransportState& state) {
    const TransportDecision d = decide_transport(action, state);
    return !d.command && d.error != nullptr && d.error[0] != '\0';
}

int main() {
    // Request names.
    CHECK(parse_transport_action("{\"action\":\"play\"}") == TransportAction::Play, "play");
    CHECK(parse_transport_action("{\"action\":\"pause\"}") == TransportAction::Pause, "pause");
    CHECK(parse_transport_action("{\"action\": \"toggle\"}") == TransportAction::Toggle, "toggle with a space");
    CHECK(parse_transport_action("{\"action\":\"stop\"}") == TransportAction::Stop, "stop");
    CHECK(parse_transport_action("{\"action\":\"next\"}") == TransportAction::Next, "next");
    CHECK(parse_transport_action("{\"action\":\"previous\"}") == TransportAction::Previous, "previous");
    CHECK(!parse_transport_action(nullptr), "no arguments");
    CHECK(!parse_transport_action("{}"), "no action");
    CHECK(!parse_transport_action("{\"action\":1}"), "a number is not an action");
    CHECK(!parse_transport_action("{\"action\":\"nextt\"}"), "a longer word is refused");
    CHECK(!parse_transport_action("{\"action\":\"Play\"}"), "names are exact");
    CHECK(!parse_transport_action("{\"action\":\"volume\"}"), "volume is not a transport action");
    CHECK(!parse_transport_action("{\"action\":\"play"), "an unterminated string is refused");

    TransportState state;
    // Nothing connected, or a server with no controller state: refuse.
    CHECK(refused(TransportAction::Toggle, state), "not connected");
    state.connected = true;
    CHECK(refused(TransportAction::Play, state), "connected without controller state");
    state.controller = true;
    CHECK(refused(TransportAction::Next, state), "nothing supported");

    state.support = {true, true, true, true, true};
    CHECK(becomes(TransportAction::Play, state, TransportCommand::Play), "play");
    CHECK(becomes(TransportAction::Pause, state, TransportCommand::Pause), "pause");
    CHECK(becomes(TransportAction::Stop, state, TransportCommand::Stop), "stop");
    CHECK(becomes(TransportAction::Next, state, TransportCommand::Next), "next");
    CHECK(becomes(TransportAction::Previous, state, TransportCommand::Previous), "previous");
    // Toggle follows the group's playback state.
    state.playing = false;
    CHECK(becomes(TransportAction::Toggle, state, TransportCommand::Play), "toggle starts a stopped group");
    state.playing = true;
    CHECK(becomes(TransportAction::Toggle, state, TransportCommand::Pause), "toggle pauses a playing group");
    state.support.pause = false;
    CHECK(becomes(TransportAction::Toggle, state, TransportCommand::Stop), "toggle stops what cannot pause");
    CHECK(refused(TransportAction::Pause, state), "an explicit pause is not turned into a stop");
    state.support.stop = false;
    CHECK(refused(TransportAction::Toggle, state), "toggle with neither pause nor stop");
    state.playing = false;
    state.support.play = false;
    CHECK(refused(TransportAction::Toggle, state), "toggle with no play");
    state.support.next = false;
    CHECK(refused(TransportAction::Next, state), "unsupported next");
    CHECK(becomes(TransportAction::Previous, state, TransportCommand::Previous), "previous still supported");

    // The status report's controls list.
    TransportState report;
    CHECK(transport_controls_json(report) == "[]", "no controls when disconnected");
    report.connected = true;
    report.support = {true, true, true, true, true};
    CHECK(transport_controls_json(report) == "[]", "no controls without controller state");
    report.controller = true;
    CHECK(transport_controls_json(report) == "[\"play\",\"pause\",\"stop\",\"next\",\"previous\"]", "all controls");
    report.support = {true, false, false, true, false};
    CHECK(transport_controls_json(report) == "[\"play\",\"next\"]", "a subset keeps its order");
    CHECK(std::string(transport_command_name(TransportCommand::Previous)) == "previous", "command names");

    if (g_failures) return 1;
    std::fprintf(stderr, "test_sendspin_transport: all checks passed\n");
    return 0;
}
