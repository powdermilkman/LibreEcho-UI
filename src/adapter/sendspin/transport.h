/*
 * Sendspin companion — transport requests from the device to the server.
 *
 * The Action button, the Web daemon and Home Assistant's media player ask the
 * companion to play, pause, stop or skip the Music Assistant queue this
 * speaker belongs to. The companion forwards the request through the Sendspin
 * controller role. This header holds the policy only: which request names are
 * accepted, and which controller command a request becomes given what the
 * server said it supports and whether the group is playing. It refuses rather
 * than guesses: no connection, no controller state, or an unsupported command
 * is an error the caller can report.
 *
 * No Sendspin SDK dependency, so the default suite can test it.
 */
#ifndef LIBREECHO_SENDSPIN_TRANSPORT_H
#define LIBREECHO_SENDSPIN_TRANSPORT_H

#include <cstring>
#include <optional>
#include <string>

namespace libreecho::sendspin {

enum class TransportAction { Play, Pause, Toggle, Stop, Next, Previous };
enum class TransportCommand { Play, Pause, Stop, Next, Previous };

// What the server's controller state lists as supported.
struct TransportSupport {
    bool play = false;
    bool pause = false;
    bool stop = false;
    bool next = false;
    bool previous = false;
};

struct TransportState {
    bool connected = false;       // a server connection is admitted
    bool controller = false;      // the server sent controller state
    bool playing = false;         // the group's playback state is "playing"
    TransportSupport support;
};

struct TransportDecision {
    std::optional<TransportCommand> command;
    const char* error = nullptr;  // set when command is empty
};

inline const char* transport_command_name(TransportCommand command) {
    switch (command) {
    case TransportCommand::Play: return "play";
    case TransportCommand::Pause: return "pause";
    case TransportCommand::Stop: return "stop";
    case TransportCommand::Next: return "next";
    case TransportCommand::Previous: return "previous";
    }
    return "";
}

// The request's {"action":"..."} argument. Exact names only; anything else
// (missing, a non-string, a longer or unknown word) is refused.
inline std::optional<TransportAction> parse_transport_action(const char* args) {
    if (args == nullptr) return std::nullopt;
    const char* key = std::strstr(args, "\"action\"");
    if (key == nullptr) return std::nullopt;
    const char* p = key + 8;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p != ':') return std::nullopt;
    ++p;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p != '"') return std::nullopt;
    ++p;
    const char* end = std::strchr(p, '"');
    if (end == nullptr) return std::nullopt;
    const std::string name(p, static_cast<size_t>(end - p));
    if (name == "play") return TransportAction::Play;
    if (name == "pause") return TransportAction::Pause;
    if (name == "toggle") return TransportAction::Toggle;
    if (name == "stop") return TransportAction::Stop;
    if (name == "next") return TransportAction::Next;
    if (name == "previous") return TransportAction::Previous;
    return std::nullopt;
}

inline TransportDecision decide_transport(TransportAction action, const TransportState& state) {
    if (!state.connected) return {std::nullopt, "no Sendspin server is connected"};
    if (!state.controller)
        return {std::nullopt, "the Sendspin server offers no playback control"};
    const TransportSupport& s = state.support;
    const auto pick = [](bool supported, TransportCommand command) -> TransportDecision {
        if (supported) return {command, nullptr};
        return {std::nullopt, "the Sendspin server does not support this command"};
    };
    switch (action) {
    case TransportAction::Play: return pick(s.play, TransportCommand::Play);
    case TransportAction::Pause: return pick(s.pause, TransportCommand::Pause);
    case TransportAction::Stop: return pick(s.stop, TransportCommand::Stop);
    case TransportAction::Next: return pick(s.next, TransportCommand::Next);
    case TransportAction::Previous: return pick(s.previous, TransportCommand::Previous);
    case TransportAction::Toggle:
        if (!state.playing) return pick(s.play, TransportCommand::Play);
        // A queue that cannot pause (a live radio stream) is stopped instead.
        if (s.pause) return {TransportCommand::Pause, nullptr};
        return pick(s.stop, TransportCommand::Stop);
    }
    return {std::nullopt, "unknown transport action"};
}

// The status report's "controls" array, in a fixed order.
inline std::string transport_controls_json(const TransportState& state) {
    if (!state.connected || !state.controller) return "[]";
    std::string out = "[";
    const auto add = [&out](bool supported, const char* name) {
        if (!supported) return;
        if (out.size() > 1) out += ',';
        out += '"';
        out += name;
        out += '"';
    };
    add(state.support.play, "play");
    add(state.support.pause, "pause");
    add(state.support.stop, "stop");
    add(state.support.next, "next");
    add(state.support.previous, "previous");
    return out + "]";
}

}  // namespace libreecho::sendspin

#endif
