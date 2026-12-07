#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#define LE_BACKEND_LINUX_TESTING
#define main backend_linux_test_main
#include "../src/backend_linux.c"
#undef main

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Music Assistant playback as sendspind reports it: what the Now playing card
   and the transport see. */
static int test_adapter_rc;
static char test_socket[128], test_command[32], test_args[96];

int le_backend_linux_test_adapter_command(const char *socket_path,
                                          const char *command,
                                          const char *args,
                                          char *response,
                                          size_t response_size)
{
    snprintf(test_socket, sizeof(test_socket), "%s", socket_path ? socket_path : "");
    snprintf(test_command, sizeof(test_command), "%s", command ? command : "");
    snprintf(test_args, sizeof(test_args), "%s", args ? args : "");
    if (response && response_size)
        snprintf(response, response_size, "{\"sent\":\"pause\"}");
    return test_adapter_rc;
}

static void reset(struct le_playback_state *p, const char *state)
{
    memset(p, 0, sizeof(*p));
    copy_string(p->state, sizeof(p->state), state);
}

#define PLAYING "{\"connected\":true,\"server\":\"Music \\\"Title\\\" Assistant\",\"playback\":\"playing\",\"controls\":[\"play\",\"pause\",\"next\"],\"now_playing\":{\"title\":\"Wonderwall\",\"artist\":\"Oasis\",\"album\":\"Morning Glory\",\"duration_ms\":258000,\"progress_ms\":61000,\"artwork\":4},\"color\":{\"primary\":[1,2,3]}}"

int main(void)
{
    struct le_playback_state p;

    /* Playing: the track, its timing, the cover counter and the controls. */
    reset(&p, "idle");
    playback_from_sendspin(&p, PLAYING);
    assert(!strcmp(p.state, "playing") && !strcmp(p.source, "sendspin") && p.media_active);
    assert(!strcmp(p.title, "Wonderwall") && !strcmp(p.artist, "Oasis") &&
           !strcmp(p.album, "Morning Glory") && p.metadata_available);
    assert(p.duration_ms == 258000 && p.position_ms == 61000 && p.artwork == 4);
    assert(p.can_play && p.can_pause && p.can_next && !p.can_previous);

    /* Stopped with a track named: paused, resumable, not on the media bus. */
    reset(&p, "idle");
    playback_from_sendspin(&p, "{\"connected\":true,\"playback\":\"stopped\",\"controls\":[\"play\",\"previous\"],\"now_playing\":{\"title\":\"Song 2\",\"artist\":null,\"album\":null,\"duration_ms\":0,\"progress_ms\":0,\"artwork\":null},\"color\":null}");
    assert(!strcmp(p.state, "paused") && !strcmp(p.source, "sendspin") && !p.media_active);
    assert(!strcmp(p.title, "Song 2") && !p.artist[0] && !p.album[0]);
    assert(p.duration_ms == 0 && p.position_ms == 0 && p.artwork == 0);
    assert(p.can_play && !p.can_pause && !p.can_next && p.can_previous);

    /* Stopped with nothing named, or no server: the engine's idle stands. */
    reset(&p, "idle");
    playback_from_sendspin(&p, "{\"connected\":true,\"playback\":\"stopped\",\"controls\":[],\"now_playing\":null,\"color\":null}");
    assert(!strcmp(p.state, "idle") && !p.source[0]);
    reset(&p, "idle");
    playback_from_sendspin(&p, "{\"connected\":false,\"playback\":null,\"controls\":[],\"now_playing\":null}");
    assert(!strcmp(p.state, "idle") && !p.source[0]);

    /* An announcement or alarm keeps the card even while music is queued. */
    reset(&p, "announcing");
    playback_from_sendspin(&p, PLAYING);
    assert(!strcmp(p.state, "announcing") && !p.source[0]);
    reset(&p, "alarm");
    playback_from_sendspin(&p, PLAYING);
    assert(!strcmp(p.state, "alarm"));

    /* A paused queue never claims an engine that is playing something else. */
    reset(&p, "playing");
    copy_string(p.source, sizeof(p.source), "radio");
    copy_string(p.title, sizeof(p.title), "Station");
    playback_from_sendspin(&p, "{\"connected\":true,\"playback\":\"stopped\",\"controls\":[\"play\"],\"now_playing\":{\"title\":\"Song 2\",\"duration_ms\":0,\"progress_ms\":0,\"artwork\":null}}");
    assert(!strcmp(p.source, "radio") && !strcmp(p.title, "Station"));

    /* Position never runs past the end. */
    reset(&p, "idle");
    playback_from_sendspin(&p, "{\"connected\":true,\"playback\":\"playing\",\"controls\":[],\"now_playing\":{\"title\":\"x\",\"duration_ms\":1000,\"progress_ms\":5000,\"artwork\":1}}");
    assert(p.duration_ms == 1000 && p.position_ms == 1000 && !p.can_play && !p.can_pause);

    /* The transport goes to sendspind's socket, and only the four actions. */
    test_adapter_rc = LE_OK;
    assert(playback_transport(NULL, "pause") == LE_OK);
    assert(!strcmp(test_socket, LE_SENDSPIN_SOCK) && !strcmp(test_command, "transport") &&
           !strcmp(test_args, "{\"action\":\"pause\"}"));
    assert(playback_transport(NULL, "next") == LE_OK && !strcmp(test_args, "{\"action\":\"next\"}"));
    test_command[0] = '\0';
    assert(playback_transport(NULL, "stop") == LE_INVALID && !test_command[0]);
    assert(playback_transport(NULL, "toggle") == LE_INVALID);
    assert(playback_transport(NULL, NULL) == LE_INVALID);
    test_adapter_rc = LE_IO;
    assert(playback_transport(NULL, "play") == LE_IO);

    puts("backend linux playback: ok");
    return 0;
}
