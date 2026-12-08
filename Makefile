CC ?= cc
CROSS_COMPILE ?=
PREFIX ?= /usr/local
DESTDIR ?=
CSTD ?= -std=c99
WARN = -Wall -Wextra -Wpedantic
OS_VERSION ?= $(shell tr -d '\r\n' < VERSION)
# Snapshot provenance once per make invocation, not once per object recipe.
# Command-line/environment values supplied by Platform remain authoritative.
ifndef SOURCE_COMMIT
SOURCE_COMMIT := $(shell sh tools/source-provenance.sh --field commit 2>/dev/null || printf unknown)
endif
ifndef SOURCE_DIRTY
SOURCE_DIRTY := $(shell sh tools/source-provenance.sh --field dirty 2>/dev/null || printf unknown)
endif
ifndef SOURCE_DIGEST
SOURCE_DIGEST := $(shell sh tools/source-provenance.sh --field digest 2>/dev/null || printf unknown)
endif
# The snapshot is authoritative for this whole build. Export it so a nested make
# (recursive $(MAKE), release, or the test runner) reuses these exact values.
# Otherwise the nested make recomputes provenance; once the suite has changed
# tracked sources its different -DLE_SOURCE_* macros redefine the inherited ones,
# which -Werror turns into a hard failure (e.g. test-esphome-radio-controls).
export SOURCE_COMMIT SOURCE_DIRTY SOURCE_DIGEST
override CPPFLAGS += -D_POSIX_C_SOURCE=200809L -Isrc/adapter -DLE_TLS_AVAILABLE=$(TLS_AVAILABLE) -DLE_OS_VERSION=\"$(OS_VERSION)\" \
    -DLE_SOURCE_COMMIT=\"$(SOURCE_COMMIT)\" -DLE_SOURCE_DIRTY=\"$(SOURCE_DIRTY)\" \
    -DLE_SOURCE_DIGEST=\"$(SOURCE_DIGEST)\"
CFLAGS ?= -O2
BUILD = build
TARGET = $(BUILD)/libreecho-web
LOGD_TARGET = $(BUILD)/libreecho-logd
ADAPTER_TARGETS = $(BUILD)/libreecho-networkd $(BUILD)/libreecho-timed $(BUILD)/libreecho-audiod $(BUILD)/libreecho-micd $(BUILD)/libreecho-ledd $(BUILD)/libreecho-buttond $(BUILD)/libreecho-watchdogd $(BUILD)/libreecho-timerd $(BUILD)/libreecho-capture-mux $(BUILD)/libreecho-radiod $(BUILD)/libreecho-btd $(BUILD)/libreecho-airplayd $(BUILD)/libreecho-ttsd $(BUILD)/libreecho-esphomed $(BUILD)/libreecho-mdnsd
NETWORKD_SOURCES = src/adapter/networkd.c src/adapter/network_health.c \
	src/adapter/gateway_probe.c src/adapter/network_recovery.c \
	src/adapter/adapter_server.c src/log.c
TIMED_SOURCES = src/adapter/timed.c src/log.c
AUDIOD_SOURCES = src/adapter/audiod.c src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c
MICD_SOURCES = src/adapter/micd.c src/adapter/voice_dsp.c src/adapter/mic_beamformer.c src/adapter/mic_watch.c src/adapter/adapter_server.c src/log.c
LEDD_SOURCES = src/adapter/ledd.c src/adapter/adapter_server.c src/log.c \
	src/adapter/led_output.c src/adapter/music_visualizer_protocol.c \
	src/adapter/led_music_director.c src/adapter/led_music_render.c
BUTTOND_SOURCES = src/adapter/buttond.c src/adapter/buttond_timing.c src/adapter/buttond_gesture.c src/adapter/adapter_client.c src/json.c src/log.c
WATCHDOGD_SOURCES = src/adapter/watchdogd.c src/adapter/watchdog_policy.c src/service_env.c src/adapter/adapter_client.c src/json.c src/log.c
CAPTURE_MUX_SOURCES = src/adapter/capture_mux.c src/adapter/mic_array_render.c
RADIOD_SOURCES = src/adapter/radiod.c src/adapter/radio_resample.c src/adapter/radio_aac.c src/adapter/radio_ts.c src/adapter/radio_hls.c src/adapter/radio_opus.c src/adapter/adapter_server.c src/log.c src/json.c $(TLS_SOURCES)
# Optional Ogg Opus decode. The default build keeps radio_opus.c as its honest
# stub and links nothing extra; supplying RADIOD_OPUS_PREFIX -- the pinned
# static prefix built by the Platform tool build_opus.sh -- defines
# LE_RADIOD_ENABLE_OPUS for radiod.c and radio_opus.c together and links the
# three archives. The default make never fetches or builds the stack.
RADIOD_OPUS_PREFIX ?=
RADIOD_OPUS_LIBS ?= $(if $(strip $(RADIOD_OPUS_PREFIX)),\
	$(RADIOD_OPUS_PREFIX)/lib/libopusfile.a $(RADIOD_OPUS_PREFIX)/lib/libopus.a $(RADIOD_OPUS_PREFIX)/lib/libogg.a)
RADIOD_OPUS_CPPFLAGS = $(if $(strip $(RADIOD_OPUS_PREFIX)),\
	-DLE_RADIOD_ENABLE_OPUS -I$(RADIOD_OPUS_PREFIX)/include/opus -I$(RADIOD_OPUS_PREFIX)/include)
BTD_SOURCES = src/adapter/btd.c src/adapter/bt_adv_proxy.c src/adapter/bt_profile.c src/adapter/radio_resample.c src/adapter/bt_mgmt_events.c src/adapter/bt_pairing_events.c src/adapter/bt-sbc/sbc.c src/adapter/bt-sbc/sbc_primitives.c src/adapter/bt-sbc/sbc_primitives_neon.c src/adapter/bt-sbc/sbc_primitives_armv6.c src/adapter/bt-sbc/sbc_primitives_sse.c src/adapter/bt-sbc/sbc_primitives_mmx.c src/adapter/bt-sbc/sbc_primitives_iwmmxt.c src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c
AIRPLAYD_SOURCES = src/adapter/airplayd.c src/adapter/mdns_client.c src/adapter/mdns_lease.c src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c
TIMERD_SOURCES = src/adapter/timerd.c src/adapter/timer_schedule.c src/adapter/adapter_client.c src/adapter/adapter_server.c src/json.c src/log.c
TTSD_SOURCES = src/adapter/ttsd.c src/adapter/tts_engine_mock.c src/adapter/adapter_server.c src/log.c
TTSD_SHERPA_CXX_SOURCES = src/adapter/tts_engine_sherpa.cpp
# ESPHome Noise is mandatory in every shipped build. Host developers may use
# system mbedTLS 3.6 headers/libraries, or an already-staged static prefix:
#   make ESPHOMED_TLS_PREFIX=/path/to/mbedtls all
# Platform builds supply ESPHOMED_NOISE=1, explicit ESPHOMED_TLS_LIBS archives,
# and CPPFLAGS=-I/path/to/include. Missing crypto is a build error, not a stub.
ESPHOMED_NOISE ?= 1
ESPHOMED_TLS_PREFIX ?=
ESPHOMED_TLS_LIBS ?= $(if $(strip $(ESPHOMED_TLS_PREFIX)),$(ESPHOMED_TLS_PREFIX)/lib/libmbedtls.a $(ESPHOMED_TLS_PREFIX)/lib/libmbedx509.a $(ESPHOMED_TLS_PREFIX)/lib/libmbedcrypto.a,-lmbedtls -lmbedx509 -lmbedcrypto)
ifneq ($(strip $(ESPHOMED_TLS_PREFIX)),)
override CPPFLAGS += -I$(ESPHOMED_TLS_PREFIX)/include
endif
ESPHOMED_SOURCES = src/adapter/esphomed.c src/adapter/intercom.c src/adapter/esphome_proto.c src/adapter/esphome_ble_proxy.c src/adapter/esphome_ble_gatt.c \
	src/adapter/esphome_frame.c src/adapter/esphome_noise.c src/adapter/esphome_playback.c \
	src/adapter/radio_resample.c src/adapter/mdns_client.c src/adapter/mdns_lease.c \
	src/adapter/voice_ns.c src/adapter/voice_whisper.c src/adapter/sound_activity.c src/adapter/sleep_timer.c src/adapter/auto_restart.c src/config_store.c src/json.c src/wake_model.c src/wake_model_store.c src/wake_model_fetch.c src/service_env.c
ESPHOMED_TEST_TLS_PREFIX ?= $(ESPHOMED_TLS_PREFIX)
ESPHOMED_CRYPTO_PYTHON ?= python3
ESPHOMED_AIO_PYTHON ?= python3
# The real-HA gate is separate from native-client interoperability.
ESPHOME_HA_PYTHON ?=
LOGD_SOURCES = src/logd.c src/log.c
TLS_SOURCES = $(if $(and $(strip $(WEB_TLS_LIBS)),$(strip $(RADIOD_TLS_LIBS))),src/tls.c,src/tls_stub.c)
TLS_AVAILABLE = $(if $(and $(strip $(WEB_TLS_LIBS)),$(strip $(RADIOD_TLS_LIBS))),1,0)
SOURCES = src/main.c src/http_server.c src/inherited_fds.c $(TLS_SOURCES) src/api.c src/sound_store.c src/provision.c src/update_identity.c src/diagnostic_export.c src/boot_control.c src/feature_provenance.c src/authority_provenance.c src/factory_reset.c src/auth.c src/backend.c src/backend_mock.c src/backend_linux.c src/config_store.c src/event_bus.c src/json.c src/log.c src/service_env.c src/adapter/adapter_client.c src/adapter/adapter_server.c src/wake_model.c src/wake_model_store.c src/adapter/mdns_client.c src/adapter/mdns_lease.c src/peer_auth.c src/adapter/timer_schedule.c src/adapter/voice_clip_store.c src/adapter/tuner_trace.c
OBJECTS = $(SOURCES:src/%.c=$(BUILD)/%.o)
NETWORKD_OBJECTS = $(NETWORKD_SOURCES:src/%.c=$(BUILD)/%.o)
TIMED_OBJECTS = $(TIMED_SOURCES:src/%.c=$(BUILD)/%.o)
AUDIOD_OBJECTS = $(AUDIOD_SOURCES:src/%.c=$(BUILD)/%.o)
MICD_OBJECTS = $(MICD_SOURCES:src/%.c=$(BUILD)/%.o)
LEDD_OBJECTS = $(LEDD_SOURCES:src/%.c=$(BUILD)/%.o)
BUTTOND_OBJECTS = $(BUTTOND_SOURCES:src/%.c=$(BUILD)/%.o)
WATCHDOGD_OBJECTS = $(WATCHDOGD_SOURCES:src/%.c=$(BUILD)/%.o)
TIMERD_OBJECTS = $(TIMERD_SOURCES:src/%.c=$(BUILD)/%.o)
CAPTURE_MUX_OBJECTS = $(CAPTURE_MUX_SOURCES:src/%.c=$(BUILD)/%.o)
RADIOD_CODEC_SOURCES = src/adapter/radio_aac.c src/adapter/radio_ts.c src/adapter/radio_hls.c src/adapter/radio_resample.c
RADIOD_OBJECTS = $(RADIOD_SOURCES:src/%.c=$(BUILD)/%.o) $(HELIX_AAC_OBJECTS)
# Vendored Helix fixed-point AAC decoder (third-party/helix-aac). Upstream code
# is built as shipped with its warnings off; LibreEcho's own wrapper
# (src/adapter/radio_aac.c) keeps the strict flags and sees the decoder headers
# through HELIX_AAC_CPPFLAGS only.
HELIX_AAC_CPPFLAGS = -DARDUINO -Ithird-party/helix-aac/shim -Ithird-party/helix-aac
HELIX_AAC_SOURCES = $(filter-out %/shim,$(wildcard third-party/helix-aac/*.c))
HELIX_AAC_OBJECTS = $(HELIX_AAC_SOURCES:third-party/helix-aac/%.c=$(BUILD)/helix-aac/%.o)
BTD_OBJECTS = $(BTD_SOURCES:src/%.c=$(BUILD)/%.o)
AIRPLAYD_OBJECTS = $(AIRPLAYD_SOURCES:src/%.c=$(BUILD)/%.o)
TTSD_OBJECTS = $(TTSD_SOURCES:src/%.c=$(BUILD)/%.o)
ESPHOMED_OBJECTS = $(ESPHOMED_SOURCES:src/%.c=$(BUILD)/%.o)
LOGD_OBJECTS = $(LOGD_SOURCES:src/%.c=$(BUILD)/%.o)
comma := ,
GC_LDFLAGS ?= $(if $(filter Darwin,$(shell uname -s)),-Wl$(comma)-dead_strip,-Wl$(comma)--gc-sections)

.PHONY: all adapters clean release provenance test install test-esphome check-esphomed-crypto
all: CPPFLAGS += -DLE_DEV_CONTROLS=1
all: $(TARGET) $(LOGD_TARGET) adapters

# WEB_TLS_LIBS, like RADIOD_TLS_LIBS, must follow the objects for a static link.
$(TARGET): $(OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(OBJECTS) $(LDFLAGS) $(WEB_TLS_LIBS) -o $@

$(LOGD_TARGET): $(LOGD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(LOGD_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/libreecho-networkd: $(NETWORKD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(NETWORKD_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/libreecho-timed: $(TIMED_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(TIMED_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/adapter/audiod.o: src/adapter/earcon.h
$(BUILD)/libreecho-audiod: $(AUDIOD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(AUDIOD_OBJECTS) $(LDFLAGS) -lm -o $@

$(BUILD)/libreecho-micd: $(MICD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(MICD_OBJECTS) $(LDFLAGS) -lm -o $@

$(BUILD)/libreecho-ledd: $(LEDD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(LEDD_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/libreecho-buttond: $(BUTTOND_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(BUTTOND_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/libreecho-watchdogd: $(WATCHDOGD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(WATCHDOGD_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/libreecho-timerd: $(TIMERD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(TIMERD_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/libreecho-capture-mux: $(CAPTURE_MUX_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(CAPTURE_MUX_OBJECTS) $(LDFLAGS) -lm -o $@

# RADIOD_TLS_LIBS is empty unless a TLS build supplies it; the libraries must
# follow the objects so a static link resolves in one pass.
$(BUILD)/libreecho-radiod: $(RADIOD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(RADIOD_OBJECTS) $(RADIOD_OPUS_LIBS) $(LDFLAGS) -lm $(RADIOD_TLS_LIBS) -o $@

$(BUILD)/libreecho-btd: $(BTD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(BTD_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/libreecho-airplayd: $(AIRPLAYD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(AIRPLAYD_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/libreecho-ttsd: $(TTSD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(TTSD_OBJECTS) $(LDFLAGS) -lpthread -lm -o $@

# The shared supervisor ships in the image like the other daemons, so it is
# built with the same language level, warnings and feature macros rather than a
# one-off command line.
$(BUILD)/libreecho-mdnsd: src/adapter/mdnsd.c src/adapter/mdns_lease.c src/adapter/mdns_lease.h
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)$(CC) $(CPPFLAGS) $(CSTD) $(WARN) $(CFLAGS) -Isrc -Isrc/adapter \
		src/adapter/mdnsd.c src/adapter/mdns_lease.c $(LDFLAGS) -o $@

.PHONY: test-mdns
test-mdns:
	mkdir -p $(BUILD)
	$(CC) -std=c99 -Wall -Wextra -Werror -Isrc/adapter tests/test_mdns_lease.c src/adapter/mdns_lease.c -o $(BUILD)/test-mdns-lease
	./$(BUILD)/test-mdns-lease
	python3 tests/test_mdns_supervisor.py
	python3 tests/test_mdns_hostname.py
	python3 tests/test_mdns_client.py
	python3 tests/test_mdns_wyoming.py
	python3 tests/test_mdns_esphome.py
	python3 tests/test_mdns_sendspin.py
	python3 tests/test_mdns_libreecho.py

# Signed device-to-device messages (#450): HMAC, pairing code, key file,
# forged/replayed packets refused.
.PHONY: test-peer-auth
test-peer-auth:
	mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror -Isrc tests/test_peer_auth.c src/peer_auth.c -o $(BUILD)/test-peer-auth
	./$(BUILD)/test-peer-auth

# Only the nearest device answers (#408): claim format, ranking, timing,
# switch and pairing, forged/replayed claims refused, over loopback UDP.
.PHONY: test-wake-arbiter
test-wake-arbiter:
	mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror -Isrc tests/test_wake_arbiter.c src/adapter/wake_arbiter.c src/peer_auth.c src/json.c -lm -o $(BUILD)/test-wake-arbiter
	./$(BUILD)/test-wake-arbiter

# Echo intercom transport: audio both ways, jitter buffer, tokens, endings, over loopback UDP.
.PHONY: test-intercom
test-intercom:
	mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror -Isrc tests/test_intercom.c src/adapter/intercom.c -lm -o $(BUILD)/test-intercom
	./$(BUILD)/test-intercom

# Sendspin adapter contract: dependency-free, safe for the default suite. It pins
# the offline/player-only CMake shape and that the heavy SDK lane stays opt-in.
.PHONY: test-sendspin-contract
test-sendspin-contract:
	python3 tests/test_sendspin_adapter_contract.py

# Opt-in heavy lane: builds the real pinned Sendspin RC1 SDK + the adapter fixture
# through the reviewed ARMHF runtime. Selected explicitly (SENDSPIN_PLATFORM_DIR);
# fails closed when its pinned inputs are not provisioned. Never part of `make test`.
.PHONY: test-sendspin-sdk
test-sendspin-sdk:
	@test -n "$(SENDSPIN_PLATFORM_DIR)" || { printf '%s\n' 'Set SENDSPIN_PLATFORM_DIR to the LibreEcho-Platform checkout' >&2; exit 1; }
	@test -f "$(SENDSPIN_PLATFORM_DIR)/tools/mt8163-arm32/sendspin/test_sdk_build.py" || { printf '%s\n' "Sendspin SDK runner missing under: $(SENDSPIN_PLATFORM_DIR)" >&2; exit 1; }
	python3 "$(SENDSPIN_PLATFORM_DIR)/tools/mt8163-arm32/sendspin/test_sdk_build.py" -v

# Verified host SDK + production-engine-loop lane, distinct from ARM/QEMU.
# Two grouped players (real engine + sendspind each) against the pinned
# aiosendspin server: click alignment with and without DAC clock drift.
# Opt-in; SENDSPIN_SERVER_PYTHON is a Python with aiosendspin's dependencies.
.PHONY: test-sendspin-interop
test-sendspin-interop:
	SENDSPIN_PLATFORM_DIR="$(SENDSPIN_PLATFORM_DIR)" SENDSPIN_ARCHIVE_DIR="$(SENDSPIN_ARCHIVE_DIR)" SENDSPIN_SERVER_PYTHON="$(SENDSPIN_SERVER_PYTHON)" python3 -B tests/test_sendspin_interop.py

# One player (real engine + sendspind) against the pinned aiosendspin server:
# the companion's transport control command reaches the server as controller
# commands, and its status follows the group's playback state. Opt-in, with the
# same requirements as test-sendspin-interop.
.PHONY: test-sendspin-transport
test-sendspin-transport:
	SENDSPIN_PLATFORM_DIR="$(SENDSPIN_PLATFORM_DIR)" SENDSPIN_ARCHIVE_DIR="$(SENDSPIN_ARCHIVE_DIR)" SENDSPIN_SERVER_PYTHON="$(SENDSPIN_SERVER_PYTHON)" python3 -B tests/test_sendspin_transport_interop.py

.PHONY: test-sendspin-host test-sendspin-host-sanitize
test-sendspin-host:
	SENDSPIN_PLATFORM_DIR="$(SENDSPIN_PLATFORM_DIR)" SENDSPIN_ARCHIVE_DIR="$(SENDSPIN_ARCHIVE_DIR)" python3 -B tests/test_sendspin_sdk_host.py
test-sendspin-host-sanitize:
	SENDSPIN_PLATFORM_DIR="$(SENDSPIN_PLATFORM_DIR)" SENDSPIN_ARCHIVE_DIR="$(SENDSPIN_ARCHIVE_DIR)" python3 -B tests/test_sendspin_sdk_host.py --sanitize

# Sendspin native bridge: the C++20 companion's acknowledged, generation-fenced
# engine client, tested offline against the real compiled C99 engine (the Platform
# airplay audio_sink.c). Opt-in: it needs a C++20 compiler and the Platform
# airplay sources (SENDSPIN_PLATFORM_DIR), and is never part of the
# dependency-free default suite. `test-sendspin-sink-sanitize` runs the same lane
# under AddressSanitizer + UndefinedBehaviorSanitizer.
CXX ?= c++
SENDPIN_AIRPLAY = $(SENDSPIN_PLATFORM_DIR)/tools/mt8163-arm32/airplay
SENDPIN_CXXFLAGS = -std=c++20 -Wall -Wextra -Werror
SENDPIN_C99FLAGS = $(CSTD) $(WARN) -Werror
SENDPIN_LDLIBS = -lpthread

# Album-cover palette for the light ring (cover_palette.h): no SDK or Platform
# checkout needed, so it also runs on its own.
.PHONY: test-sendspin-cover-palette
test-sendspin-cover-palette:
	@mkdir -p $(BUILD)
	$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin tests/test_sendspin_cover_palette.cpp -o $(BUILD)/test-sendspin-cover-palette
	$(BUILD)/test-sendspin-cover-palette tests/fixtures/sendspin/cover-palette.jpg

.PHONY: test-sendspin-sink test-sendspin-sink-sanitize test-sendspin-sink-tsan
test-sendspin-sink: test-sendspin-cover-palette
	@test -n "$(SENDSPIN_PLATFORM_DIR)" || { printf '%s\n' 'Set SENDSPIN_PLATFORM_DIR to the LibreEcho-Platform checkout' >&2; exit 1; }
	@test -f "$(SENDPIN_AIRPLAY)/audio_sink.c" || { printf '%s\n' "Sendspin airplay engine sources missing under: $(SENDPIN_AIRPLAY)" >&2; exit 1; }
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)$(CC) $(SENDPIN_C99FLAGS) -I "$(SENDPIN_AIRPLAY)" -c "$(SENDPIN_AIRPLAY)/audio_sink.c" -o $(BUILD)/sendspin-audio_sink.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests -c src/adapter/sendspin/engine_sink.cpp -o $(BUILD)/sendspin-engine_sink.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests -c src/adapter/sendspin/engine_sink_session.cpp -o $(BUILD)/sendspin-engine_sink_session.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests tests/test_sendspin_sink.cpp $(BUILD)/sendspin-engine_sink.o $(BUILD)/sendspin-audio_sink.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-sink
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests tests/test_sendspin_lifecycle.cpp $(BUILD)/sendspin-engine_sink.o $(BUILD)/sendspin-audio_sink.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-lifecycle
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests tests/test_sendspin_ack_validation.cpp $(BUILD)/sendspin-engine_sink.o $(BUILD)/sendspin-audio_sink.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-ack-validation
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests tests/test_sendspin_session.cpp $(BUILD)/sendspin-engine_sink_session.o $(BUILD)/sendspin-engine_sink.o $(BUILD)/sendspin-audio_sink.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-session
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests tests/test_sendspin_session_concurrency.cpp $(BUILD)/sendspin-engine_sink_session.o $(BUILD)/sendspin-engine_sink.o $(BUILD)/sendspin-audio_sink.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-session-concurrency
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests tests/test_sendspin_stream_recovery.cpp $(BUILD)/sendspin-engine_sink_session.o $(BUILD)/sendspin-engine_sink.o $(BUILD)/sendspin-audio_sink.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-stream-recovery
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests tests/test_sendspin_late_credit.cpp $(BUILD)/sendspin-engine_sink.o $(BUILD)/sendspin-audio_sink.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-late-credit
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L $(SENDPIN_C99FLAGS) -Isrc -Isrc/adapter -c src/adapter/adapter_client.c -o $(BUILD)/sendspin-adapter_client.o
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L $(SENDPIN_C99FLAGS) -Isrc -c src/log.c -o $(BUILD)/sendspin-log.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -Isrc -c src/adapter/sendspin/volume_bridge.cpp -o $(BUILD)/sendspin-volume_bridge.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -Itests tests/test_sendspin_volume.cpp $(BUILD)/sendspin-volume_bridge.o $(BUILD)/sendspin-adapter_client.o $(BUILD)/sendspin-log.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-volume
	$(BUILD)/test-sendspin-volume
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -c src/adapter/sendspin/blob_store.cpp -o $(BUILD)/sendspin-blob_store.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin tests/test_sendspin_blob_store.cpp $(BUILD)/sendspin-blob_store.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-blob-store
	$(BUILD)/test-sendspin-blob-store
	$(CROSS_COMPILE)$(CC) $(SENDPIN_C99FLAGS) -Isrc/adapter -c src/adapter/mdns_client.c -o $(BUILD)/sendspin-mdns_client.o
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L $(SENDPIN_C99FLAGS) -Isrc/adapter -c src/adapter/mdns_lease.c -o $(BUILD)/sendspin-mdns_lease.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -c src/adapter/sendspin/discovery_lease.cpp -o $(BUILD)/sendspin-discovery_lease.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin tests/test_sendspin_discovery.cpp $(BUILD)/sendspin-discovery_lease.o $(BUILD)/sendspin-mdns_client.o $(BUILD)/sendspin-mdns_lease.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-discovery
	$(BUILD)/test-sendspin-discovery
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L $(SENDPIN_C99FLAGS) -Isrc -Isrc/adapter -c src/adapter/adapter_server.c -o $(BUILD)/sendspin-adapter_server.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -c src/adapter/sendspin/control_server.cpp -o $(BUILD)/sendspin-control_server.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -Isrc/adapter tests/test_sendspin_control.cpp $(BUILD)/sendspin-control_server.o $(BUILD)/sendspin-adapter_server.o $(BUILD)/sendspin-adapter_client.o $(BUILD)/sendspin-log.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-control
	$(BUILD)/test-sendspin-control
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin tests/test_sendspin_lead_policy.cpp $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-lead-policy
	$(BUILD)/test-sendspin-lead-policy
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin tests/test_sendspin_transport.cpp $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-transport
	$(BUILD)/test-sendspin-transport
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin tests/test_sendspin_now_playing.cpp $(BUILD)/sendspin-control_server.o $(BUILD)/sendspin-adapter_server.o $(BUILD)/sendspin-adapter_client.o $(BUILD)/sendspin-log.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-now-playing
	$(BUILD)/test-sendspin-now-playing
	$(BUILD)/test-sendspin-late-credit
	$(BUILD)/test-sendspin-sink
	$(BUILD)/test-sendspin-lifecycle
	$(BUILD)/test-sendspin-ack-validation
	$(BUILD)/test-sendspin-session
	$(BUILD)/test-sendspin-session-concurrency
	$(BUILD)/test-sendspin-stream-recovery

test-sendspin-sink-sanitize: SENDPIN_CXXFLAGS += -fsanitize=address,undefined -fno-omit-frame-pointer
test-sendspin-sink-sanitize: SENDPIN_C99FLAGS += -fsanitize=address,undefined -fno-omit-frame-pointer
test-sendspin-sink-sanitize: SENDPIN_LDLIBS += -fsanitize=address,undefined
test-sendspin-sink-sanitize: test-sendspin-sink

# ThreadSanitizer lane for the main-loop <-> sync-thread boundary. The SDK runs
# on_audio_write() on the sync thread and control callbacks on the main loop, so
# EngineSinkSession must synchronize its own state, not rely on EngineSink's
# per-call mutex. Object files are kept in a separate directory so the TSan
# build never mixes with the ASan/UBSan or plain objects. TSAN_OPTIONS makes any
# race report a hard failure.
SENDPIN_TSAN_BUILD = $(BUILD)/tsan
test-sendspin-sink-tsan:
	@test -n "$(SENDSPIN_PLATFORM_DIR)" || { printf '%s\n' 'Set SENDSPIN_PLATFORM_DIR to the LibreEcho-Platform checkout' >&2; exit 1; }
	@test -f "$(SENDPIN_AIRPLAY)/audio_sink.c" || { printf '%s\n' "Sendspin airplay engine sources missing under: $(SENDPIN_AIRPLAY)" >&2; exit 1; }
	@mkdir -p $(SENDPIN_TSAN_BUILD)
	$(CROSS_COMPILE)$(CC) $(SENDPIN_C99FLAGS) -fsanitize=thread -fno-omit-frame-pointer -g -I "$(SENDPIN_AIRPLAY)" -c "$(SENDPIN_AIRPLAY)/audio_sink.c" -o $(SENDPIN_TSAN_BUILD)/audio_sink.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -fsanitize=thread -fno-omit-frame-pointer -g -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests -c src/adapter/sendspin/engine_sink.cpp -o $(SENDPIN_TSAN_BUILD)/engine_sink.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -fsanitize=thread -fno-omit-frame-pointer -g -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests -c src/adapter/sendspin/engine_sink_session.cpp -o $(SENDPIN_TSAN_BUILD)/engine_sink_session.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -fsanitize=thread -fno-omit-frame-pointer -g -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests tests/test_sendspin_session_concurrency.cpp $(SENDPIN_TSAN_BUILD)/engine_sink_session.o $(SENDPIN_TSAN_BUILD)/engine_sink.o $(SENDPIN_TSAN_BUILD)/audio_sink.o $(SENDPIN_LDLIBS) -fsanitize=thread -o $(SENDPIN_TSAN_BUILD)/test-sendspin-session-concurrency
	TSAN_OPTIONS="halt_on_error=1 exitcode=66" $(SENDPIN_TSAN_BUILD)/test-sendspin-session-concurrency

# The runnable companion CLI (src/adapter/sendspind.cpp). This is the
# dependency-free build shape: --help and --check work against the real engine
# over a private SOCK_SEQPACKET socket; --run (the Sendspin SDK path) is built by
# the opt-in CMake target, not here. Never part of the default suite.
.PHONY: build-sendspind
build-sendspind:
	@test -n "$(SENDSPIN_PLATFORM_DIR)" || { printf '%s\n' 'Set SENDSPIN_PLATFORM_DIR to the LibreEcho-Platform checkout' >&2; exit 1; }
	@test -f "$(SENDPIN_AIRPLAY)/audio_sink.c" || { printf '%s\n' "Sendspin airplay engine sources missing under: $(SENDPIN_AIRPLAY)" >&2; exit 1; }
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)$(CC) $(SENDPIN_C99FLAGS) -I "$(SENDPIN_AIRPLAY)" -c "$(SENDPIN_AIRPLAY)/audio_sink.c" -o $(BUILD)/sendspin-audio_sink.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -c src/adapter/sendspin/engine_sink.cpp -o $(BUILD)/sendspin-engine_sink.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -c src/adapter/sendspin/engine_sink_session.cpp -o $(BUILD)/sendspin-engine_sink_session.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" src/adapter/sendspind.cpp $(BUILD)/sendspin-engine_sink_session.o $(BUILD)/sendspin-engine_sink.o $(BUILD)/sendspin-audio_sink.o $(SENDPIN_LDLIBS) -o $(BUILD)/sendspind

# Smoke-test the companion CLI against a real in-process engine listener.
.PHONY: test-sendspin-companion
test-sendspin-companion: build-sendspind
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests tests/test_sendspin_companion.cpp $(BUILD)/sendspin-engine_sink_session.o $(BUILD)/sendspin-engine_sink.o $(BUILD)/sendspin-audio_sink.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-companion
	SENDPIN_COMPANION_BIN="$(abspath $(BUILD)/sendspind)" $(BUILD)/test-sendspin-companion

# Run even when a binary is already present: disabling Noise must never install
# a previously built fixture. The source itself requires the mbedTLS headers.
check-esphomed-crypto:
	@test "$(ESPHOMED_NOISE)" = 1 || { printf '%s\n' 'ESPHOMED_NOISE=1 is mandatory for production' >&2; exit 1; }
	@for lib in mbedtls mbedx509 mbedcrypto; do \
		case " $(ESPHOMED_TLS_LIBS) " in *"-l$$lib "*|*"/lib$$lib.a "*) ;; \
		*) printf '%s\n' "ESPHOMED_TLS_LIBS must include $$lib (mbedTLS 3.6)" >&2; exit 1 ;; esac; \
	done

$(BUILD)/libreecho-esphomed: $(ESPHOMED_OBJECTS) | check-esphomed-crypto
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(ESPHOMED_OBJECTS) $(LDFLAGS) $(ESPHOMED_TLS_LIBS) -lm -o $@

# Full pinned interoperability is mandatory here; --host-only is never a normal
# repository test mode. The runner verifies the installed aioesphomeapi pin.
test-esphome: $(BUILD)/libreecho-radiod $(BUILD)/test-esphome-radio-controls $(BUILD)/test-esphome-remote-timer
	@test -n "$(ESPHOMED_TEST_TLS_PREFIX)" || { printf '%s\n' 'Set ESPHOMED_TEST_TLS_PREFIX to a staged mbedTLS 3.6.8 prefix' >&2; exit 1; }
	python3 tests/test_esphomed_run.py --tls-prefix "$(ESPHOMED_TEST_TLS_PREFIX)" --crypto-python "$(ESPHOMED_CRYPTO_PYTHON)" --aio-python "$(ESPHOMED_AIO_PYTHON)"
	ESPHOMED_TEST_TLS_PREFIX="$(ESPHOMED_TEST_TLS_PREFIX)" python3 tests/test_esphome_control.py
	ESPHOMED_TEST_TLS_PREFIX="$(ESPHOMED_TEST_TLS_PREFIX)" python3 tests/test_esphome_control_http.py
	ESPHOMED_TEST_TLS_PREFIX="$(ESPHOMED_TEST_TLS_PREFIX)" python3 tests/test_esphome_control_init.py
	SPEEXDSP_PREFIX="$(SPEEX_PREFIX)" python3 tests/test_esphome_wake_reload.py
	./$(BUILD)/test-esphome-radio-controls
	python3 tests/test_esphome_radio_controls.py ./$(BUILD)/libreecho-radiod
	./$(BUILD)/test-esphome-remote-timer
	python3 tests/test_esphome_shipping.py

# Execute real HA handlers, not merely the pinned native client.
.PHONY: test-ha-esphome
test-ha-esphome:
	@test -n "$(ESPHOME_HA_PYTHON)" || { printf '%s\n' 'Set ESPHOME_HA_PYTHON to the pinned Python 3.14 HA environment' >&2; exit 1; }
	@test -n "$(ESPHOMED_TEST_TLS_PREFIX)" || { printf '%s\n' 'Set ESPHOMED_TEST_TLS_PREFIX to the staged mbedTLS prefix' >&2; exit 1; }
	ESPHOME_HA_PYTHON="$(ESPHOME_HA_PYTHON)" ESPHOME_TLS_PREFIX="$(ESPHOMED_TEST_TLS_PREFIX)" python3 tests/test_ha_esphome_integration.py

$(BUILD)/test-esphome-radio-controls: tests/test_esphome_radio_controls.c src/adapter/radiod.c \
		$(RADIOD_CODEC_SOURCES) src/adapter/adapter_server.c src/json.c src/log.c $(TLS_SOURCES) $(HELIX_AAC_OBJECTS)
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections $(GC_LDFLAGS) -Isrc -Isrc/adapter $(HELIX_AAC_CPPFLAGS) \
		$(filter-out src/adapter/radiod.c,$^) $(RADIOD_TLS_LIBS) -lm -o $@

$(BUILD)/test-esphome-remote-timer: tests/test_esphome_remote_timer.c src/adapter/timerd.c \
		src/adapter/timer_schedule.c src/adapter/adapter_server.c src/json.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections $(GC_LDFLAGS) -Isrc -Isrc/adapter $< \
		src/adapter/timer_schedule.c src/adapter/adapter_server.c src/json.c src/log.c -o $@



$(BUILD)/test-button-settings: tests/test_button_settings.c \
	$(filter-out $(BUILD)/main.o $(BUILD)/http_server.o,$(OBJECTS))
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter \
		$^ $(LDFLAGS) -lm -lpthread -o $@

$(BUILD)/test-boot-control: tests/test_boot_control.c \
	src/boot_control.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc $^ -o $@


$(BUILD)/test-buttond-privacy: tests/test_buttond_privacy.c \
	tests/buttond_fixture.h src/adapter/buttond.c src/adapter/buttond_timing.c src/adapter/buttond_gesture.c \
	src/adapter/adapter_client.c src/json.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-Isrc -Isrc/adapter $< src/adapter/buttond_timing.c src/adapter/buttond_gesture.c \
		src/adapter/adapter_client.c src/json.c src/log.c -o $@

$(BUILD)/test-buttond-events: tests/test_buttond_events.c \
	tests/buttond_fixture.h src/adapter/buttond.c src/adapter/buttond_timing.c src/adapter/buttond_gesture.c \
	src/adapter/adapter_client.c src/json.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-Isrc -Isrc/adapter $< src/adapter/buttond_timing.c src/adapter/buttond_gesture.c \
		src/adapter/adapter_client.c src/json.c src/log.c -o $@

$(BUILD)/test-buttond-actions: tests/test_buttond_actions.c \
	tests/buttond_fixture.h src/adapter/buttond.c src/adapter/buttond_timing.c src/adapter/buttond_gesture.c \
	src/adapter/adapter_client.c src/json.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-Isrc -Isrc/adapter $< src/adapter/buttond_timing.c src/adapter/buttond_gesture.c \
		src/adapter/adapter_client.c src/json.c src/log.c -o $@

$(BUILD)/test-buttond-knock: tests/test_buttond_knock.c \
	tests/buttond_fixture.h src/adapter/buttond.c src/adapter/buttond_timing.c src/adapter/buttond_gesture.c \
	src/adapter/adapter_client.c src/json.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-Isrc -Isrc/adapter $< src/adapter/buttond_timing.c src/adapter/buttond_gesture.c \
		src/adapter/adapter_client.c src/json.c src/log.c -o $@

$(BUILD)/test-action-sample: tests/test_action_sample.c \
	src/adapter/audiod.c src/adapter/adapter_client.c \
	src/adapter/adapter_server.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< \
		src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
		-lm -o $@

$(BUILD)/test-sound-store: tests/test_sound_store.c src/sound_store.c src/sound_store.h src/adapter/event_sound.h
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc tests/test_sound_store.c src/sound_store.c -o $@

$(BUILD)/test-event-sound: tests/test_event_sound.c \
	src/adapter/audiod.c src/adapter/event_sound.h src/adapter/adapter_client.c \
	src/adapter/adapter_server.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< \
		src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
		-lm -o $@

$(BUILD)/test-dnd-audio: tests/test_dnd_audio.c \
	src/adapter/audiod.c src/adapter/adapter_client.c \
	src/adapter/adapter_server.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< \
		src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
		-lm -o $@

$(BUILD)/test-earcon: tests/test_earcon.c src/adapter/earcon.h \
	src/adapter/audiod.c src/adapter/adapter_client.c \
	src/adapter/adapter_server.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< \
		src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
		-lm -o $@

$(BUILD)/test-cue-rate-limit: tests/test_cue_rate_limit.c \
	src/adapter/audiod.c src/adapter/adapter_client.c \
	src/adapter/adapter_server.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< \
		src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
		-lm -o $@

$(BUILD)/test-buttond-timing: tests/test_buttond_timing.c \
	src/adapter/buttond_timing.c
	$(CC) $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-buttond-gesture: tests/test_buttond_gesture.c \
	src/adapter/buttond_gesture.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-watchdog-policy: tests/test_watchdog_policy.c \
		src/adapter/watchdog_policy.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-service-env-isolation: tests/test_service_env_isolation.c \
		src/service_env.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

# The wait behind the supervisor's recovery path: a stop request has to end the
# recovery that is in flight, not be waited out.
$(BUILD)/test-service-cancel-linux: tests/test_service_cancel_linux.c \
		src/service_env.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

# Drives the real worker, queue, thread and decoder against scripted score
# sequences; the test supplies its own le_wake_engine, so no engine library or
# model is needed to exercise the decoding rules.
$(BUILD)/test-tuner-trace: tests/test_tuner_trace.c src/adapter/tuner_trace.c src/json.c src/adapter/tuner_trace.h
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter \
		$(filter %.c,$^) -o $@

$(BUILD)/test-voice-clip-store: tests/test_voice_clip_store.c \
	src/adapter/voice_clip_store.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter \
		$^ -o $@

$(BUILD)/test-wake-decode: tests/test_wake_decode.c src/adapter/tuner_trace.c \
	src/adapter/wake_worker.c src/wake_model.c src/json.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter \
		$^ -lpthread -lm -o $@

$(BUILD)/test-wake-model: tests/test_wake_model.c src/wake_model.c \
	src/wake_model_store.c src/wake_model_fetch.c src/config_store.c src/json.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc \
		$^ -o $@

$(BUILD)/test-wake-health: tests/test_wake_health.c src/json.c src/log.c src/service_env.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-wake-health-api: tests/test_wake_health_api.c \
	$(filter-out $(BUILD)/main.o $(BUILD)/http_server.o,$(OBJECTS))
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter \
		$^ $(LDFLAGS) -lm -lpthread -o $@

$(BUILD)/test-light-sensor: tests/test_light_sensor.c \
	src/backend_linux.c src/json.c src/log.c src/service_env.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $< src/json.c src/log.c src/service_env.c -o $@

$(BUILD)/test-network-health: tests/test_network_health.c \
	src/adapter/network_health.c
	$(CC) $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

$(BUILD)/test-adapter-client-events: tests/test_adapter_client_events.c \
		src/adapter/adapter_client.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-timer-schedule: tests/test_timer_schedule.c \
		src/adapter/timer_schedule.c
	@mkdir -p $(BUILD)
	$(CC) $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

$(BUILD)/test-timer-json: tests/test_timer_json.c \
	src/backend_linux.c src/json.c src/log.c src/service_env.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_TIMER_JSON_TEST $(CSTD) $(WARN) \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-backend-mock-timers: tests/test_backend_mock_timers.c \
	src/backend_mock.c src/adapter/tuner_trace.c src/adapter/timer_schedule.c src/config_store.c src/json.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_DEV_CONTROLS -DLE_MOCK_TESTING $(CSTD) $(WARN) \
		-Werror -ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-timer-persistence: tests/test_timer_persistence.c \
	src/adapter/timerd.c src/adapter/timer_schedule.c \
	src/adapter/adapter_client.c src/adapter/adapter_server.c src/json.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -ffunction-sections -fdata-sections \
		-Wl,--gc-sections -Isrc -Isrc/adapter tests/test_timer_persistence.c \
		src/adapter/timer_schedule.c src/adapter/adapter_client.c \
		src/adapter/adapter_server.c src/json.c src/log.c -o $@

$(BUILD)/test-backend-linux-timers: tests/test_backend_linux_timers.c \
	src/json.c src/log.c src/service_env.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) \
		$(WARN) -Werror -ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-backend-linux-simulate: tests/test_backend_linux_simulate.c \
	src/json.c src/log.c src/service_env.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) \
		$(WARN) -Werror -ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-backend-linux-playback: tests/test_backend_linux_playback.c \
	src/json.c src/log.c src/service_env.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) \
		$(WARN) -Werror -ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-gateway-probe: tests/test_gateway_probe.c \
		src/adapter/gateway_probe.c
	$(CC) $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

$(BUILD)/test-bt-mgmt-events: tests/test_bt_mgmt_events.c \
		src/adapter/bt_mgmt_events.c
	$(CC) $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

$(BUILD)/test-bt-adv-proxy: tests/test_bt_adv_proxy.c \
		src/adapter/bt_adv_proxy.c
	$(CC) $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-esphome-ble-proxy: tests/test_esphome_ble_proxy.c \
		src/adapter/esphome_ble_proxy.c src/adapter/esphome_proto.c \
		src/json.c
	# esphome_proto.c's one-line `if` style trips -Wmisleading-indentation on
	# newer GCC; that file is not touched here, so only that warning is off.
	$(CC) $(CSTD) $(WARN) -Werror -Wno-misleading-indentation -Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-bt-pairing-events: tests/test_bt_pairing_events.c \
		src/adapter/bt_pairing_events.c
	$(CC) $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

$(BUILD)/test-networkd-health: $(NETWORKD_SOURCES)
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_NETWORKD_TESTING $(CSTD) \
		$(WARN) -Werror -Isrc -Isrc/adapter $^ -o $@

# Recovery AP lifecycle unit and daemon harness (#96). The unit links only the
# portable core; the daemon harness compiles the real networkd.c in
# LE_NETWORKD_TESTING mode and is driven by tests/test_network_recovery_lifecycle.py
# against isolated hostapd/dnsmasq/net-up/net-down oracles.
$(BUILD)/test_network_recovery: tests/test_network_recovery.c \
		src/adapter/network_recovery.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_RECOVERY_UNIT_TESTING $(CSTD) $(WARN) -Werror \
		-Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-networkd-recovery: src/adapter/networkd.c src/adapter/network_health.c \
		src/adapter/gateway_probe.c src/adapter/adapter_server.c src/log.c \
		src/adapter/network_recovery.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_NETWORKD_TESTING $(CSTD) $(WARN) -Werror \
		-Isrc -Isrc/adapter \
		src/adapter/networkd.c src/adapter/network_health.c \
		src/adapter/gateway_probe.c src/adapter/adapter_server.c src/log.c \
		src/adapter/network_recovery.c -o $@

$(BUILD)/test-networkd-scan-security: tests/test_networkd_scan_security.c \
	src/adapter/networkd.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter tests/test_networkd_scan_security.c -o $@

$(BUILD)/test-networkd-ap-scan: tests/test_networkd_ap_scan.c \
	src/adapter/networkd.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter tests/test_networkd_ap_scan.c -o $@

# The asynchronous recovery-scan transport (UI #288 review): nested family and
# multicast-group reply parsing, a live kernel group subscription, completion
# and dump datagram parsing, and the bounded async dispatch.
$(BUILD)/test-nl80211-scan-transport: tests/test_nl80211_scan_transport.c \
	src/adapter/networkd.c src/adapter/adapter_server.c src/log.c
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_NETWORKD_TESTING $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter tests/test_nl80211_scan_transport.c \
		src/adapter/adapter_server.c src/log.c -o $@

$(BUILD)/test-backend-linux-wifi-emission: tests/test_backend_linux_wifi_emission.c \
		src/backend_linux.c src/json.c src/log.c src/service_env.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-DLE_ADAPTER_NETWORK_SOCK='"/tmp/libreecho-network-backend-test.sock"' \
		-Isrc -Isrc/adapter tests/test_backend_linux_wifi_emission.c \
		src/json.c src/log.c src/service_env.c -o $@

$(BUILD)/test-thermal-zone-selection: tests/test_thermal_zone_selection.c \
	src/backend_linux.c src/json.c src/log.c src/service_env.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $< src/json.c src/log.c src/service_env.c -o $@

$(BUILD)/test-auth-sessions: tests/test_auth_sessions.c src/auth.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

WEB_TEST_OBJECTS = $(filter-out $(BUILD)/main.o $(BUILD)/http_server.o,$(OBJECTS))

$(BUILD)/test-http-client-state: tests/test_http_client_state.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror $< -o $@

$(BUILD)/test-auth-transport: tests/test_auth_transport.c $(WEB_TEST_OBJECTS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -Isrc $< $(WEB_TEST_OBJECTS) -lm -lpthread -o $@

$(BUILD)/test-update-upload-cleanup: tests/test_update_upload_cleanup.c src/http_server.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections -Isrc $< -o $@

$(BUILD)/test-inherited-fds: tests/test_inherited_fds.c src/inherited_fds.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

$(BUILD)/test-http-worker-registry: tests/test_http_worker_registry.c src/http_server.c src/inherited_fds.c src/tls_stub.c src/adapter/voice_stream.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections -Isrc \
		tests/test_http_worker_registry.c src/inherited_fds.c src/tls_stub.c \
		src/adapter/voice_stream.c -o $@

$(BUILD)/test-authority-provenance: tests/test_authority_provenance.c src/authority_provenance.c tests/fixtures/authority_provenance_v3.txt
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_AUTHORITY_PROVENANCE_TESTING -DLE_AUTHORITY_V3_FIXTURE='"tests/fixtures/authority_provenance_v3.txt"' $(CSTD) $(WARN) -Werror -Isrc tests/test_authority_provenance.c src/authority_provenance.c -o $@

# The per-tick time budget is lifted so the 256-step cap alone bounds a tick
# and tick-count assertions do not depend on host speed or load.
$(BUILD)/test-feature-provenance: tests/test_feature_provenance.c src/feature_provenance.c src/json.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_FEATURE_TICK_BUDGET_NS=600000000000LL -DLE_FEATURE_PROVENANCE_TESTING $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

$(BUILD)/test-diagnostic-export: tests/test_diagnostic_export.c src/json.c src/feature_provenance.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections -Isrc $^ -o $@

$(BUILD)/test-radiod-json: tests/test_radiod_json.c src/adapter/radiod.c src/json.c $(RADIOD_CODEC_SOURCES) $(HELIX_AAC_OBJECTS)
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $(HELIX_AAC_CPPFLAGS) $< src/json.c $(RADIOD_CODEC_SOURCES) $(HELIX_AAC_OBJECTS) -lm -o $@

$(BUILD)/test-radiod-mp3-frames: tests/test_radiod_mp3_frames.c tests/radiod_mp3_fixture.h src/adapter/radiod.c src/json.c $(RADIOD_CODEC_SOURCES) $(HELIX_AAC_OBJECTS)
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $(HELIX_AAC_CPPFLAGS) $< src/json.c $(RADIOD_CODEC_SOURCES) $(HELIX_AAC_OBJECTS) -lm -o $@

$(BUILD)/test-factory-reset: tests/test_factory_reset.c src/factory_reset.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

# The reboot, the privilege check, the init scripts and the file-existence probe
# are the four boundaries the reset crosses, so they are wrapped rather than
# replaced: the backend under test is the shipped one, compiled unmodified. The
# test includes src/backend_linux.c itself, so that file is a dependency of the
# rule but not a separately linked object.
$(BUILD)/test-factory-reset-linux: tests/test_factory_reset_linux.c \
		src/backend_linux.c src/factory_reset.c src/json.c src/log.c \
		src/service_env.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter \
		-Wl,--wrap=le_service_command -Wl,--wrap=geteuid -Wl,--wrap=sync \
		-Wl,--wrap=reboot -Wl,--wrap=access -Wl,--wrap=unlink \
		$< src/factory_reset.c src/json.c src/log.c src/service_env.c -o $@

# Restart-to-installer request file: the test includes backend_linux.c and wraps
# geteuid/reboot so it runs unprivileged and proves the daemon never reboots.
$(BUILD)/test-reboot-bootloader-request: tests/test_reboot_bootloader_request.c \
		src/backend_linux.c src/json.c src/log.c src/service_env.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter \
		-Wl,--wrap=geteuid -Wl,--wrap=reboot \
		$< src/json.c src/log.c src/service_env.c -o $@

$(BUILD)/test-update-identity: tests/test_update_identity.c src/update_identity.c
	@mkdir -p $(BUILD)
	# --wrap lets the torn-read fixture stand at the reader's own open of the
	# record: the test counts every open the reader makes and commits the next
	# check record there, as the update helper's atomic rename would.
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc \
		-Wl,--wrap=fopen $^ -o $@

$(BUILD)/test-audiod-review: tests/test_audiod_review.c src/owner_eq.h src/room_eq.h \
		src/adapter/audiod.c src/adapter/adapter_client.c \
		src/adapter/adapter_server.c src/log.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< \
		src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
		-lm -o $@

$(BUILD)/test-led-night-review: tests/test_led_night_review.c \
	src/adapter/ledd.c src/adapter/adapter_server.c src/log.c \
	src/adapter/led_output.c src/adapter/music_visualizer_protocol.c \
	src/adapter/led_music_director.c src/adapter/led_music_render.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< \
		src/adapter/led_output.c src/adapter/music_visualizer_protocol.c \
		src/adapter/led_music_director.c src/adapter/led_music_render.c \
		src/adapter/adapter_server.c src/log.c -o $@

$(BUILD)/test-led-room-light: tests/test_led_room_light.c \
	src/adapter/ledd.c src/adapter/adapter_server.c src/log.c \
	src/adapter/led_output.c src/adapter/music_visualizer_protocol.c \
	src/adapter/led_music_director.c src/adapter/led_music_render.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< \
		src/adapter/led_output.c src/adapter/music_visualizer_protocol.c \
		src/adapter/led_music_director.c src/adapter/led_music_render.c \
		src/adapter/adapter_server.c src/log.c -o $@

# Compiles ledd.c into the test so the real request handler runs: the wake
# indicator's brightness has to be resolved by the daemon, not asserted about.
$(BUILD)/test-wake-led-profile: tests/test_wake_led_profile.c \
	src/adapter/ledd.c src/adapter/adapter_server.c src/log.c \
	src/adapter/led_output.c src/adapter/music_visualizer_protocol.c \
	src/adapter/led_music_director.c src/adapter/led_music_render.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< \
		src/adapter/led_output.c src/adapter/music_visualizer_protocol.c \
		src/adapter/led_music_director.c src/adapter/led_music_render.c \
		src/adapter/adapter_server.c src/log.c -o $@

# sherpa-onnx backed ttsd (cross-compiled ARM32, static).  Uses the real
# ZipVoice neural TTS engine instead of the mock sine chirp.  Requires
# SHERPA_PREFIX (sherpa-onnx install) and ORT_BUILD (onnxruntime build dir).
SHERPA_PREFIX ?=
ORT_BUILD ?=
ORT_PREFIX ?=
RE2_ARCHIVE ?=
ESPEAK_SRC ?=
FLITE_SRC ?=
SPEEX_PREFIX ?=
ARM_SPEEX_PREFIX ?=
# build_micro_wake_word.sh exports these three paths.  The same variables
# carry the host archives for test-wake-engine-mww.
WAKE_TFLM_INCLUDE ?=
WAKE_TFLM_LIB ?=
WAKE_TFLM_FRONTEND_LIB ?=
WAKE_ARM_CXXFLAGS = -march=armv7-a -mfpu=neon-vfpv4 \
	-mfloat-abi=hard -std=c++17 -O3 -ffunction-sections \
	-fdata-sections -Wall -Wextra -Wpedantic -Werror \
	-Isrc -Isrc/adapter
ORT_ARCHIVES = \
	$(ORT_BUILD)/libonnxruntime_session.a \
	$(ORT_BUILD)/libonnxruntime_optimizer.a \
	$(ORT_BUILD)/libonnxruntime_providers.a \
	$(ORT_BUILD)/libonnxruntime_graph.a \
	$(ORT_BUILD)/libonnxruntime_framework.a \
	$(ORT_BUILD)/libonnxruntime_common.a \
	$(ORT_BUILD)/libonnxruntime_mlas.a \
	$(ORT_BUILD)/libonnxruntime_util.a \
	$(ORT_BUILD)/libonnxruntime_flatbuffers.a \
	$(ORT_BUILD)/libonnxruntime_lora.a \
	$(ORT_BUILD)/_deps/onnx-build/libonnx.a \
	$(ORT_BUILD)/_deps/onnx-build/libonnx_proto.a \
	$(ORT_BUILD)/_deps/protobuf-build/libprotobuf-lite.a \
	$(ORT_BUILD)/_deps/flatbuffers-build/libflatbuffers.a \
	$(RE2_ARCHIVE)
ORT_ABSEIL = $$(find $(ORT_BUILD)/_deps/abseil_cpp-build -name '*.a')
SHERPA_CXXFLAGS = -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard -std=c++17 -O2 \
	-Isrc -Isrc/adapter -I$(SHERPA_PREFIX)/include -I$(ESPEAK_SRC)/src/include \
	-I$(FLITE_SRC)/include
SHERPA_LDFLAGS = -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard \
	-static -static-libstdc++ -static-libgcc \
	-L$(SHERPA_PREFIX)/lib

$(BUILD)/tts_engine_sherpa.arm.o: $(TTSD_SHERPA_CXX_SOURCES)
	$(CROSS_COMPILE)g++ $(SHERPA_CXXFLAGS) -c $< -o $@

$(BUILD)/ttsd.arm.o: src/adapter/ttsd.c
	$(CROSS_COMPILE)$(CC) -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard \
		-D_POSIX_C_SOURCE=200809L -DLE_TTSD_ENGINE_SHERPA -std=c99 -O2 -Isrc -Isrc/adapter -c $< -o $@

$(BUILD)/adapter_server.arm.o: src/adapter/adapter_server.c
	$(CROSS_COMPILE)$(CC) -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard \
		-D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Isrc -Isrc/adapter -c $< -o $@

$(BUILD)/log.arm.o: src/log.c
	$(CROSS_COMPILE)$(CC) -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard \
		-D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Isrc -c $< -o $@

$(BUILD)/libreecho-ttsd-sherpa: $(BUILD)/ttsd.arm.o $(BUILD)/tts_engine_sherpa.arm.o \
		$(BUILD)/adapter_server.arm.o $(BUILD)/log.arm.o
	$(CROSS_COMPILE)g++ $(SHERPA_LDFLAGS) \
		$(BUILD)/ttsd.arm.o $(BUILD)/tts_engine_sherpa.arm.o \
		$(BUILD)/adapter_server.arm.o $(BUILD)/log.arm.o \
		-L$(FLITE_SRC)/build/arm-linux-gnueabihf/lib \
		-lflite_cmu_us_slt -lflite_cmu_us_awb -lflite_cmu_us_rms \
		-lflite_cmu_us_kal -lflite_usenglish -lflite_cmulex \
		-lflite_cmu_indic_lang -lflite_cmu_grapheme_lang \
		-lflite_cmu_indic_lex -lflite_cmu_grapheme_lex -lflite \
		-lsherpa-onnx-c-api -lsherpa-onnx-core -lsherpa-onnx-cxx-api \
		-lespeak-ng -lpiper_phonemize -lssentencepiece_core \
		-lkaldi-native-fbank-core -lkissfft-float \
		-lsherpa-onnx-fst -lsherpa-onnx-fstfar -lsherpa-onnx-kaldifst-core \
		-lkaldi-decoder-core -lucd \
		-Wl,--start-group $(ORT_ARCHIVES) $(ORT_ABSEIL) -Wl,--end-group \
		-lpthread -ldl -lm -o $@

# Sound events (soundd). The host build links a deterministic fake classifier
# so the daemon is testable without a model; the device build links YAMNet on
# the full ONNX Runtime the Piper voice already builds (ORT_BUILD).
SOUNDD_C_SOURCES = src/adapter/soundd.c src/adapter/sound_events.c \
	src/adapter/voice_stream.c src/json.c
$(BUILD)/libreecho-soundd: $(SOUNDD_C_SOURCES) src/adapter/sound_classifier_fake.c \
		src/adapter/sound_events.h src/adapter/sound_classifier.h \
		src/adapter/voice_stream.h src/json.h
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror \
		-Isrc -Isrc/adapter $(filter %.c,$^) -lm -o $@

$(BUILD)/test-sound-events: tests/test_sound_events.c src/adapter/sound_events.c \
		src/adapter/sound_events.h
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror \
		-Isrc -Isrc/adapter $(filter %.c,$^) -lm -o $@

$(BUILD)/sound_classifier_onnx.arm.o: src/adapter/sound_classifier_onnx.cpp \
		src/adapter/sound_classifier.h src/adapter/sound_events.h
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)g++ -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard -std=c++17 -O2 \
		-Wall -Wextra -Werror -Isrc -Isrc/adapter -I$(ORT_PREFIX)/include \
		$(if $(WAKE_ORT_SOURCE),-I$(WAKE_ORT_SOURCE)/include) -c $< -o $@

$(BUILD)/libreecho-soundd-onnx-arm32: $(SOUNDD_C_SOURCES) $(BUILD)/sound_classifier_onnx.arm.o \
		src/adapter/sound_events.h src/adapter/sound_classifier.h
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -march=armv7-a \
		-mfpu=neon-vfpv4 -mfloat-abi=hard -Wall -Wextra -Wpedantic -Werror \
		-Isrc -Isrc/adapter -c src/adapter/soundd.c -o $(BUILD)/soundd.arm.o
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -march=armv7-a \
		-mfpu=neon-vfpv4 -mfloat-abi=hard -Isrc -Isrc/adapter \
		-c src/adapter/sound_events.c -o $(BUILD)/sound_events.arm.o
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -march=armv7-a \
		-mfpu=neon-vfpv4 -mfloat-abi=hard -Isrc -Isrc/adapter \
		-c src/adapter/voice_stream.c -o $(BUILD)/voice_stream.sound.arm.o
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -march=armv7-a \
		-mfpu=neon-vfpv4 -mfloat-abi=hard -Isrc -c src/json.c -o $(BUILD)/json.sound.arm.o
	$(CROSS_COMPILE)g++ $(SHERPA_LDFLAGS) $(BUILD)/soundd.arm.o $(BUILD)/sound_events.arm.o \
		$(BUILD)/voice_stream.sound.arm.o $(BUILD)/json.sound.arm.o \
		$(BUILD)/sound_classifier_onnx.arm.o \
		-Wl,--start-group $(ORT_ARCHIVES) $(ORT_ABSEIL) -Wl,--end-group \
		-lpthread -ldl -lm -o $@

$(BUILD)/test-voice-ns: tests/test_voice_ns.c src/adapter/voice_ns.c src/adapter/voice_ns.h
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc -Isrc/adapter $(filter %.c,$^) -lm -o $@

$(BUILD)/test-voice-aec: tests/test_voice_aec.c src/adapter/voice_aec.c \
		src/adapter/voice_aec.h
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc -I$(SPEEX_PREFIX)/include \
		$(filter %.c,$^) $(SPEEX_PREFIX)/lib/libspeexdsp.a -lm -o $@

$(BUILD)/test-voice-aec-post: tests/test_voice_aec_post.c src/adapter/voice_aec.c \
		src/adapter/voice_aec.h
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc -I$(SPEEX_PREFIX)/include \
		$(filter %.c,$^) $(SPEEX_PREFIX)/lib/libspeexdsp.a -lm -o $@

$(BUILD)/test-sbc-codec: tests/test_sbc_codec.c $(BUILD)/adapter/bt-sbc/sbc.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_neon.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_armv6.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_sse.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_mmx.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_iwmmxt.o
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -lm -o $@

$(BUILD)/test-sdp-wire-format: tests/test_sdp_wire_format.c \
		$(BUILD)/adapter/bt_profile.o $(BUILD)/adapter/radio_resample.o \
		$(BUILD)/log.o \
		$(BUILD)/adapter/bt-sbc/sbc.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_neon.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_armv6.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_sse.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_mmx.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_iwmmxt.o
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -lm -o $@

$(BUILD)/test-bt-a2dp-source: tests/test_bt_a2dp_source.c \
		src/adapter/bt_a2dp_source.c \
		$(BUILD)/adapter/bt-sbc/sbc.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_neon.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_armv6.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_sse.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_mmx.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_iwmmxt.o
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -lm -o $@

$(BUILD)/test-avdtp-wire-format: tests/test_avdtp_wire_format.c \
		$(BUILD)/adapter/bt_profile.o $(BUILD)/adapter/radio_resample.o \
		$(BUILD)/log.o \
		$(BUILD)/adapter/bt-sbc/sbc.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_neon.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_armv6.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_sse.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_mmx.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_iwmmxt.o
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -lm -o $@

$(BUILD)/test-avrcp-wire-format: tests/test_avrcp_wire_format.c \
		$(BUILD)/adapter/bt_profile.o $(BUILD)/adapter/radio_resample.o \
		$(BUILD)/log.o \
		$(BUILD)/adapter/bt-sbc/sbc.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_neon.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_armv6.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_sse.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_mmx.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_iwmmxt.o
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -lm -o $@

$(BUILD)/test-voice-reference: tests/test_voice_reference.c src/adapter/voice_reference.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc -I$(SPEEX_PREFIX)/include \
		$^ $(SPEEX_PREFIX)/lib/libspeexdsp.a -lm -o $@

$(BUILD)/test-voice-aec-guard: tests/test_voice_aec_guard.c \
		src/adapter/voice_aec_guard.c src/adapter/voice_aec.c \
		src/adapter/voice_reference.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc -Isrc/adapter -I$(SPEEX_PREFIX)/include \
		$^ $(SPEEX_PREFIX)/lib/libspeexdsp.a -lm -o $@

$(BUILD)/test-timezone: tests/test_timezone.c src/timezone.h
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc tests/test_timezone.c -o $@


$(BUILD)/test-auto-restart: tests/test_auto_restart.c src/adapter/auto_restart.c src/adapter/auto_restart.h src/json.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< src/adapter/auto_restart.c src/json.c -o $@

$(BUILD)/test-sleep-timer: tests/test_sleep_timer.c src/adapter/sleep_timer.c src/adapter/sleep_timer.h
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< src/adapter/sleep_timer.c -o $@

$(BUILD)/test-sound-activity: tests/test_sound_activity.c src/adapter/sound_activity.c src/adapter/sound_activity.h
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< src/adapter/sound_activity.c -lm -o $@
$(BUILD)/test-knock-detector: tests/test_knock_detector.c src/adapter/knock_detector.c src/adapter/knock_detector.h
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< src/adapter/knock_detector.c -lm -o $@

$(BUILD)/test-smoke-alarm-detector: tests/test_smoke_alarm_detector.c src/adapter/smoke_alarm_detector.c src/adapter/smoke_alarm_detector.h
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< src/adapter/smoke_alarm_detector.c -lm -o $@

$(BUILD)/test-mic-lanes: tests/test_mic_lanes.c src/adapter/mic_lanes.c src/adapter/mic_lanes.h src/adapter/mic_beamformer.c src/adapter/mic_beamformer.h
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< src/adapter/mic_lanes.c src/adapter/mic_beamformer.c -lm -o $@

$(BUILD)/test-false-wake-guard: tests/test_false_wake_guard.c src/adapter/false_wake_guard.c src/adapter/false_wake_guard.h
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< src/adapter/false_wake_guard.c -lm -o $@

$(BUILD)/test-wake-led: tests/test_wake_led.c src/adapter/wake_led.c \
		src/adapter/adapter_client.c src/log.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -o $@

$(BUILD)/test-voice-stream: tests/test_voice_stream.c \
		src/adapter/voice_stream.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -o $@

$(BUILD)/mock-audio-adapter: tests/mock_audio_adapter.c \
		src/adapter/adapter_server.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -o $@

$(BUILD)/mock-voice-source: tests/mock_voice_source.c \
		src/adapter/voice_stream.c src/adapter/adapter_server.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -o $@

$(BUILD)/test-voice-whisper: tests/test_voice_whisper.c \
		src/adapter/voice_whisper.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc tests/test_voice_whisper.c \
		src/adapter/voice_whisper.c -o $@

$(BUILD)/test-voice-pipeline-restart: tests/test_voice_pipeline_restart.c \
	src/api.c src/wake_model.c src/wake_model_store.c src/backend.c src/json.c src/config_store.c src/service_env.c src/adapter/timer_schedule.c src/adapter/voice_clip_store.c src/adapter/tuner_trace.c
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $< src/backend.c src/json.c src/config_store.c src/service_env.c src/adapter/voice_clip_store.c src/adapter/tuner_trace.c -o $@

$(BUILD)/test-voice-pipeline-env-isolation: tests/test_voice_pipeline_env_isolation.c \
	src/api.c src/wake_model.c src/wake_model_store.c src/backend.c src/json.c src/config_store.c src/service_env.c src/adapter/timer_schedule.c src/adapter/voice_clip_store.c src/adapter/tuner_trace.c
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $< src/backend.c src/json.c src/config_store.c src/service_env.c src/adapter/voice_clip_store.c src/adapter/tuner_trace.c -o $@

$(BUILD)/test-home-assistant-discovery: tests/test_home_assistant_discovery_lifecycle.c \
	src/api.c src/wake_model.c src/wake_model_store.c src/backend.c src/json.c src/config_store.c \
	src/service_env.c src/adapter/timer_schedule.c
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $< src/backend.c src/json.c src/config_store.c \
		src/service_env.c src/adapter/voice_clip_store.c src/adapter/tuner_trace.c -o $@

$(BUILD)/libreecho-waked: src/adapter/waked.c src/adapter/voice_aec.c src/adapter/mic_lanes.c src/adapter/mic_beamformer.c \
		src/adapter/voice_aec_guard.c src/adapter/voice_reference.c src/adapter/voice_dsp.c \
		src/adapter/voice_stream.c src/adapter/knock_detector.c src/adapter/wake_arbiter.c \
		src/adapter/smoke_alarm_detector.c src/adapter/false_wake_guard.c \
		src/adapter/wake_led.c src/adapter/adapter_client.c \
		src/adapter/adapter_server.c src/log.c src/json.c src/wake_model.c src/peer_auth.c src/adapter/voice_clip_store.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc -I$(SPEEX_PREFIX)/include \
		$(filter %.c,$^) $(SPEEX_PREFIX)/lib/libspeexdsp.a -lm -o $@

$(BUILD)/libreecho-waked-arm32: src/adapter/waked.c src/adapter/voice_aec.c src/adapter/mic_lanes.c src/adapter/mic_beamformer.c \
		src/adapter/voice_aec_guard.c src/adapter/voice_reference.c src/adapter/voice_dsp.c \
		src/adapter/voice_stream.c src/adapter/knock_detector.c src/adapter/wake_arbiter.c \
		src/adapter/smoke_alarm_detector.c src/adapter/false_wake_guard.c \
		src/adapter/wake_led.c src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c src/json.c src/wake_model.c src/peer_auth.c src/adapter/voice_clip_store.c
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O3 \
		-march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard \
		-ffunction-sections -fdata-sections -Wall -Wextra \
		-Wpedantic -Werror -Isrc -I$(ARM_SPEEX_PREFIX)/include \
		$(filter %.c,$^) $(ARM_SPEEX_PREFIX)/lib/libspeexdsp.a \
		-static -Wl,--gc-sections -lm -o $@

$(BUILD)/wake_engine_mww.arm.o: src/adapter/wake_engine_mww.cpp
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)g++ $(WAKE_ARM_CXXFLAGS) \
		$(if $(strip $(WAKE_TFLM_INCLUDE)),-isystem $(WAKE_TFLM_INCLUDE)) \
		-c $< -o $@

# Host engine test.  WAKE_TEST_MODELS must name the models/v2 directory from
# esphome/micro-wake-word-models at the pinned commit
# 40ff33f57f8fc6ad71a75ef085abbf742495b225; the recipe stages the per-word
# folders the engine expects.
WAKE_TEST_MODELS ?=
$(BUILD)/test-wake-engine-mww: tests/test_wake_engine_mww.cpp \
		src/adapter/wake_engine_mww.cpp
	@mkdir -p $(BUILD)
	$(CXX) -std=c++17 -O2 -Wall -Wextra -Wpedantic -Werror \
		-Isrc -Isrc/adapter \
		$(if $(strip $(WAKE_TFLM_INCLUDE)),-isystem $(WAKE_TFLM_INCLUDE)) \
		$(filter %.cpp,$^) $(WAKE_TFLM_LIB) $(WAKE_TFLM_FRONTEND_LIB) \
		-lpthread -lm -o $@

test-wake-engine-mww: $(BUILD)/test-wake-engine-mww
	@test -d "$(WAKE_TEST_MODELS)" || { \
		echo "error: WAKE_TEST_MODELS is required; set it to models/v2 from" \
			"esphome/micro-wake-word-models commit" \
			"40ff33f57f8fc6ad71a75ef085abbf742495b225" >&2; exit 1; }
	@rm -rf $(BUILD)/mww-models
	@mkdir -p $(BUILD)/mww-models/alexa $(BUILD)/mww-models/okay_nabu \
		$(BUILD)/mww-models/vad
	@cp $(WAKE_TEST_MODELS)/alexa.json $(WAKE_TEST_MODELS)/alexa.tflite \
		$(BUILD)/mww-models/alexa/
	@cp $(WAKE_TEST_MODELS)/okay_nabu.json \
		$(WAKE_TEST_MODELS)/okay_nabu.tflite $(BUILD)/mww-models/okay_nabu/
	@cp $(WAKE_TEST_MODELS)/vad.json $(WAKE_TEST_MODELS)/vad.tflite \
		$(BUILD)/mww-models/vad/
	./$(BUILD)/test-wake-engine-mww $(BUILD)/mww-models \
		tests tests/fixtures/wake_engine_mww_expected.txt

$(BUILD)/wake-adapter-client-arm32: tests/wake_adapter_client.c \
		src/adapter/adapter_client.c src/log.c
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -Os \
		-march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard \
		-ffunction-sections -fdata-sections -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -static \
		-Wl,--gc-sections -o $@

$(BUILD)/wake_engine_mww.arm.o: src/adapter/wake_engine.h

$(BUILD)/waked.mww.arm.o: src/adapter/adapter.h \
	src/adapter/voice_aec.h src/adapter/voice_aec_guard.h src/adapter/voice_dsp.h \
	src/adapter/voice_reference.h src/adapter/voice_stream.h \
	src/adapter/knock_detector.h src/adapter/wake_arbiter.h \
	src/adapter/smoke_alarm_detector.h src/adapter/false_wake_guard.h \
	src/adapter/mic_lanes.h src/adapter/wake_led.h \
	src/adapter/wake_worker.h src/json.h
$(BUILD)/wake_arbiter.mww.arm.o: src/adapter/wake_arbiter.h src/peer_auth.h
$(BUILD)/voice_aec.mww.arm.o: src/adapter/voice_aec.h src/adapter/voice_aec3.h
$(BUILD)/voice_aec_guard.mww.arm.o: src/adapter/voice_aec_guard.h \
	src/adapter/voice_aec.h src/adapter/voice_reference.h
$(BUILD)/knock_detector.mww.arm.o: src/adapter/knock_detector.h
$(BUILD)/smoke_alarm_detector.mww.arm.o: src/adapter/smoke_alarm_detector.h
$(BUILD)/false_wake_guard.mww.arm.o: src/adapter/false_wake_guard.h
$(BUILD)/mic_lanes.mww.arm.o: src/adapter/mic_lanes.h \
	src/adapter/mic_beamformer.h src/adapter/voice_aec3.h
$(BUILD)/mic_beamformer.mww.arm.o: src/adapter/mic_beamformer.h \
	src/adapter/mic_array_geometry.h
$(BUILD)/voice_reference.mww.arm.o: src/adapter/voice_reference.h
$(BUILD)/voice_dsp.mww.arm.o: src/adapter/voice_dsp.h
$(BUILD)/wake_worker.mww.arm.o: src/adapter/wake_worker.h \
	src/adapter/wake_engine.h src/adapter/tuner_trace.h
$(BUILD)/tuner_trace.mww.arm.o: src/adapter/tuner_trace.h

# WebRTC AEC3 for the device daemon (optional).  The build passes
# ARM_WEBRTC_APM_CFLAGS / ARM_WEBRTC_APM_LIBS, normally from
# `pkg-config --static webrtc-audio-processing-1` against a static ARM
# prefix; left empty, waked has the Speex canceller only.
ARM_WEBRTC_APM_CFLAGS ?=
ARM_WEBRTC_APM_LIBS ?=
ifneq ($(strip $(ARM_WEBRTC_APM_LIBS)),)
MWW_AEC3_DEFINE = -DLE_VOICE_AEC3
MWW_AEC3_OBJECTS = $(BUILD)/voice_aec3.mww.arm.o
endif

$(BUILD)/voice_aec3.mww.arm.o: src/adapter/voice_aec3.cc src/adapter/voice_aec3.h
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)g++ -std=c++17 -O2 -march=armv7-a \
		-mfpu=neon-vfpv4 -mfloat-abi=hard -ffunction-sections \
		-fdata-sections -Wall -Isrc/adapter $(ARM_WEBRTC_APM_CFLAGS) \
		-c $< -o $@

# Host check of the AEC3 wrapper and the engine switch (needs
# webrtc-audio-processing-1 headers and libraries, e.g. Debian trixie's
# libwebrtc-audio-processing-dev):
#   make build/test-voice-aec3 SPEEX_PREFIX=... \
#     WEBRTC_APM_CFLAGS="$$(pkg-config --cflags webrtc-audio-processing-1)" \
#     WEBRTC_APM_LIBS="$$(pkg-config --libs webrtc-audio-processing-1)"
WEBRTC_APM_CFLAGS ?=
WEBRTC_APM_LIBS ?=
$(BUILD)/test-voice-aec3: tests/test_voice_aec_post.c src/adapter/voice_aec.c \
		src/adapter/voice_aec.h src/adapter/voice_aec3.cc src/adapter/voice_aec3.h
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -DLE_VOICE_AEC3 -DLE_TEST_AEC3 -Isrc \
		-Isrc/adapter -I$(SPEEX_PREFIX)/include \
		-c tests/test_voice_aec_post.c -o $(BUILD)/test-voice-aec3-main.o
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -DLE_VOICE_AEC3 -Isrc -Isrc/adapter \
		-I$(SPEEX_PREFIX)/include \
		-c src/adapter/voice_aec.c -o $(BUILD)/test-voice-aec3-aec.o
	$(CXX) -std=c++17 -O2 -Wall -Isrc/adapter $(WEBRTC_APM_CFLAGS) \
		-c src/adapter/voice_aec3.cc -o $(BUILD)/test-voice-aec3-wrap.o
	$(CXX) $(BUILD)/test-voice-aec3-main.o $(BUILD)/test-voice-aec3-aec.o \
		$(BUILD)/test-voice-aec3-wrap.o $(SPEEX_PREFIX)/lib/libspeexdsp.a \
		$(WEBRTC_APM_LIBS) -lm -o $@

# The microWakeWord daemon compiles the shared sources with
# LE_WAKE_ENGINE_MWW, which is what makes waked.c select the microWakeWord
# engine and its status banner.
$(BUILD)/%.mww.arm.o: src/adapter/%.c
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L \
		-DLE_WAKE_ENGINE_MWW $(MWW_AEC3_DEFINE) \
		-std=c99 -O3 -march=armv7-a \
		-mfpu=neon-vfpv4 -mfloat-abi=hard -ffunction-sections \
		-fdata-sections -Wall -Wextra -Wpedantic -Werror \
		-Isrc -Isrc/adapter -I$(ARM_SPEEX_PREFIX)/include \
		-c $< -o $@

$(BUILD)/log.mww.arm.o: src/log.c
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L \
		-std=c99 -O3 -march=armv7-a \
		-mfpu=neon-vfpv4 -mfloat-abi=hard -ffunction-sections \
		-fdata-sections -Wall -Wextra -Wpedantic -Werror \
		-Isrc -Isrc/adapter -c $< -o $@

$(BUILD)/json.mww.arm.o: src/json.c src/json.h
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L \
		-std=c99 -O3 -march=armv7-a \
		-mfpu=neon-vfpv4 -mfloat-abi=hard -ffunction-sections \
		-fdata-sections -Wall -Wextra -Wpedantic -Werror \
		-Isrc -Isrc/adapter -c $< -o $@

$(BUILD)/wake_model.mww.arm.o: src/wake_model.c src/wake_model.h
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L \
		-std=c99 -O3 -march=armv7-a \
		-mfpu=neon-vfpv4 -mfloat-abi=hard -ffunction-sections \
		-fdata-sections -Wall -Wextra -Wpedantic -Werror \
		-Isrc -Isrc/adapter -c $< -o $@

$(BUILD)/peer_auth.mww.arm.o: src/peer_auth.c src/peer_auth.h src/le_sha256.h
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L \
		-std=c99 -O3 -march=armv7-a \
		-mfpu=neon-vfpv4 -mfloat-abi=hard -ffunction-sections \
		-fdata-sections -Wall -Wextra -Wpedantic -Werror \
		-Isrc -Isrc/adapter -c $< -o $@

# The microWakeWord daemon, linked against the engine and the TFLM archives
# that Platform's feat/micro-wake-word builds.
WAKE_DAEMON_MWW_ARM_OBJECTS = $(BUILD)/waked.mww.arm.o \
	$(BUILD)/knock_detector.mww.arm.o \
	$(BUILD)/smoke_alarm_detector.mww.arm.o \
	$(BUILD)/false_wake_guard.mww.arm.o \
	$(BUILD)/mic_lanes.mww.arm.o \
	$(BUILD)/mic_beamformer.mww.arm.o \
	$(BUILD)/voice_aec.mww.arm.o \
	$(BUILD)/voice_aec_guard.mww.arm.o \
	$(BUILD)/voice_reference.mww.arm.o \
	$(BUILD)/voice_dsp.mww.arm.o \
	$(BUILD)/voice_stream.mww.arm.o \
	$(BUILD)/wake_worker.mww.arm.o \
	$(BUILD)/tuner_trace.mww.arm.o \
	$(BUILD)/wake_led.mww.arm.o \
	$(BUILD)/wake_arbiter.mww.arm.o \
	$(BUILD)/peer_auth.mww.arm.o \
	$(BUILD)/voice_clip_store.mww.arm.o \
	$(BUILD)/adapter_client.mww.arm.o \
	$(BUILD)/adapter_server.mww.arm.o \
	$(BUILD)/log.mww.arm.o \
	$(BUILD)/json.mww.arm.o \
	$(BUILD)/wake_model.mww.arm.o \
	$(BUILD)/wake_engine_mww.arm.o

$(BUILD)/libreecho-waked-mww-arm32: $(WAKE_DAEMON_MWW_ARM_OBJECTS) $(MWW_AEC3_OBJECTS)
	$(CROSS_COMPILE)g++ -march=armv7-a -mfpu=neon-vfpv4 \
		-mfloat-abi=hard -static -static-libstdc++ -static-libgcc \
		-Wl,--gc-sections -o $@ $^ \
		$(ARM_WEBRTC_APM_LIBS) \
		$(ARM_SPEEX_PREFIX)/lib/libspeexdsp.a \
		-Wl,--start-group $(WAKE_TFLM_LIB) $(WAKE_TFLM_FRONTEND_LIB) \
		-Wl,--end-group -lpthread -ldl -lm

adapters: $(ADAPTER_TARGETS)

$(BUILD)/adapter/watchdogd.o $(BUILD)/adapter/esphomed.o $(BUILD)/api.o: src/esphome_health.h src/json.h
$(BUILD)/test-voice-pipeline-restart $(BUILD)/test-voice-pipeline-env-isolation $(BUILD)/test-home-assistant-discovery: tests/esphome_process_fixture.h src/esphome_health.h | $(BUILD)/libreecho-esphomed
$(BUILD)/libreecho-waked $(BUILD)/libreecho-waked-arm32: src/json.h src/adapter/wake_worker.h src/adapter/wake_arbiter.h src/peer_auth.h

# -MMD -MP records which headers each object was built from, so editing a
# header rebuilds what included it.  Without this the tree compiled
# cleanly against stale objects: adding a field to struct api_context
# left main.o holding the old layout, and the daemon failed at runtime
# with "Unable to initialise authentication" for no visible reason.
# -MP emits a phony target per header so a deleted or renamed header
# does not wedge the build with "No rule to make target".
$(BUILD)/helix-aac/%.o: third-party/helix-aac/%.c
	@mkdir -p $(BUILD)/helix-aac
	$(CROSS_COMPILE)$(CC) $(CSTD) $(CFLAGS) $(HELIX_AAC_CPPFLAGS) -w -MMD -MP -c $< -o $@

$(BUILD)/adapter/radio_aac.o: CPPFLAGS += $(HELIX_AAC_CPPFLAGS)

# Opus flag stamp. radiod.c and radio_opus.c must always be compiled with the
# same LE_RADIOD_ENABLE_OPUS state, and switching RADIOD_OPUS_PREFIX on or off
# must rebuild both objects rather than reusing one built for the other state
# (a stale `opus:false` after enabling, or a stale `opus:true` after removing
# the prefix). The stamp's content encodes the exact compile flags; it is
# rewritten only when they change, so an unchanged invocation rebuilds nothing.
RADIOD_OPUS_STAMP = $(BUILD)/.radiod-opus-flags
$(RADIOD_OPUS_STAMP): FORCE
	@mkdir -p $(BUILD)
	@printf '%s\n' '$(RADIOD_OPUS_CPPFLAGS)' | cmp -s - $@ || \
		printf '%s\n' '$(RADIOD_OPUS_CPPFLAGS)' > $@

$(BUILD)/adapter/radiod.o $(BUILD)/adapter/radio_opus.o: CPPFLAGS += $(RADIOD_OPUS_CPPFLAGS)
$(BUILD)/adapter/radiod.o $(BUILD)/adapter/radio_opus.o: $(RADIOD_OPUS_STAMP)

.PHONY: FORCE
FORCE:

$(BUILD)/%.o: src/%.c
	@mkdir -p $(BUILD) $(BUILD)/adapter $(BUILD)/adapter/bt-sbc
	$(CROSS_COMPILE)$(CC) $(CPPFLAGS) $(CSTD) $(WARN) $(CFLAGS) -MMD -MP -Isrc -c $< -o $@

$(BUILD)/backend_linux.o $(BUILD)/backend_mock.o: VERSION src/version.h

# Pull in the header dependencies recorded by -MMD.  Wildcard rather than a
# computed list so it works before anything has been built, and -include so
# a first build with no .d files present is not an error.
-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)

release: clean
	$(MAKE) CROSS_COMPILE="$(CROSS_COMPILE)" CC="$(CC)" CPPFLAGS='$(CPPFLAGS)' ESPHOMED_NOISE="$(ESPHOMED_NOISE)" ESPHOMED_TLS_PREFIX="$(ESPHOMED_TLS_PREFIX)" ESPHOMED_TLS_LIBS="$(ESPHOMED_TLS_LIBS)" WEB_TLS_LIBS="$(WEB_TLS_LIBS)" RADIOD_TLS_LIBS="$(RADIOD_TLS_LIBS)" CFLAGS="-Os -ffunction-sections -fdata-sections" LDFLAGS="$(GC_LDFLAGS)" $(TARGET) $(LOGD_TARGET) $(ADAPTER_TARGETS)
	$(MAKE) provenance

provenance:
	@mkdir -p $(BUILD)
	@sh tools/source-provenance.sh --json > $(BUILD)/source-provenance.json

test:
	$(MAKE) clean
	$(MAKE) all
	ESPHOMED_TEST_TLS_PREFIX="$(ESPHOMED_TEST_TLS_PREFIX)" ESPHOMED_CRYPTO_PYTHON="$(ESPHOMED_CRYPTO_PYTHON)" ESPHOMED_AIO_PYTHON="$(ESPHOMED_AIO_PYTHON)" sh tests/run_tests.sh

install: $(TARGET) $(LOGD_TARGET) adapters
	install -d $(DESTDIR)$(PREFIX)/sbin $(DESTDIR)$(PREFIX)/share/libreecho/web $(DESTDIR)/etc/libreecho $(DESTDIR)/etc/init.d $(DESTDIR)/var/log/libreecho
	install -m 0755 $(TARGET) $(DESTDIR)$(PREFIX)/sbin/libreecho-web
	install -m 0755 $(LOGD_TARGET) $(DESTDIR)$(PREFIX)/sbin/libreecho-logd
	install -m 0755 $(ADAPTER_TARGETS) $(DESTDIR)$(PREFIX)/sbin/
	cp -R web/* $(DESTDIR)$(PREFIX)/share/libreecho/web/
	install -d $(DESTDIR)$(PREFIX)/share/libreecho/sounds
	install -m 0644 sounds/*.raw $(DESTDIR)$(PREFIX)/share/libreecho/sounds/
	install -m 0600 config/defaults.json $(DESTDIR)/etc/libreecho/web-config.json
	install -m 0755 init/libreecho-web.init init/libreecho-logd.init init/libreecho-networkd.init init/libreecho-timed.init init/libreecho-audiod.init init/libreecho-micd.init init/libreecho-ledd.init init/libreecho-buttond.init init/libreecho-watchdogd.init init/libreecho-timerd.init init/libreecho-radiod.init init/libreecho-btd.init init/libreecho-airplayd.init init/libreecho-ttsd.init init/libreecho-waked.init init/libreecho-esphomed.init init/libreecho-mdnsd.init $(DESTDIR)/etc/init.d/
	install -m 0644 config/ntp.conf $(DESTDIR)/etc/libreecho/ntp.conf
	install -d $(DESTDIR)/etc/libreecho/avahi-services
	install -m 0644 config/esphome.service $(DESTDIR)/etc/libreecho/avahi-services/esphome.service

clean:
	rm -f $(BUILD)/libreecho-wyomingd $(BUILD)/libreecho-wyomingd-test $(BUILD)/test-wyomingd $(BUILD)/adapter/wyomingd.o
	rm -f $(shell find $(BUILD) -name '*.d' 2>/dev/null)
	rm -f $(BUILD)/.radiod-opus-flags
	rm -rf $(BUILD)/opus-host-prefix $(BUILD)/led-core
	rm -f $(BUILD)/tls.o $(BUILD)/tls_stub.o
	rm -f $(CAPTURE_MUX_OBJECTS) $(RADIOD_OBJECTS) $(OBJECTS) $(NETWORKD_OBJECTS) $(TIMED_OBJECTS) $(AUDIOD_OBJECTS) $(MICD_OBJECTS) $(LEDD_OBJECTS) \
		$(LOGD_OBJECTS) $(WATCHDOGD_OBJECTS) $(BTD_OBJECTS) $(AIRPLAYD_OBJECTS) $(TTSD_OBJECTS) \
		$(TIMERD_OBJECTS) \
		$(ESPHOMED_OBJECTS) \
		$(ADAPTER_TARGETS) \
		$(TARGET) $(LOGD_TARGET)
	rm -f $(BUILD)/libreecho-waked $(BUILD)/libreecho-waked-arm32 \
		$(BUILD)/libreecho-waked-mww-arm32 \
		$(BUILD)/test-voice-aec $(BUILD)/test-voice-reference \
		$(BUILD)/test-voice-aec-guard $(BUILD)/test-voice-aec-post \
		$(BUILD)/test-voice-ns \
		$(BUILD)/test-network-health $(BUILD)/test-gateway-probe \
		$(BUILD)/test-button-settings $(BUILD)/test-buttond-privacy \
		$(BUILD)/test-buttond-events $(BUILD)/test-buttond-actions $(BUILD)/test-buttond-knock \
		$(BUILD)/test-buttond-timing \
		$(BUILD)/test-action-sample \
		$(BUILD)/test-dnd-audio \
		$(BUILD)/test-networkd-health $(BUILD)/test-networkd-ap-scan \
		$(BUILD)/test-backend-linux-wifi-emission \
		$(BUILD)/test_network_recovery $(BUILD)/test-networkd-recovery \
		$(BUILD)/test-backend-linux-timers $(BUILD)/test-backend-linux-simulate $(BUILD)/test-backend-linux-playback $(BUILD)/test-factory-reset \
		$(BUILD)/test-update-identity \
		$(BUILD)/test-thermal-zone-selection \
		$(BUILD)/test-light-sensor \
		$(BUILD)/test-auth-transport $(BUILD)/test-radiod-json \
		$(BUILD)/test-radiod-mp3-frames \
		$(BUILD)/test-http-worker-registry $(BUILD)/test-http-client-state \
		$(BUILD)/test-wake-decode \
		$(BUILD)/test-wake-led $(BUILD)/test-knock-detector $(BUILD)/test-sound-activity $(BUILD)/test-sleep-timer $(BUILD)/test-auto-restart $(BUILD)/test-smoke-alarm-detector $(BUILD)/test-timezone \
		$(BUILD)/test-voice-stream \
		$(BUILD)/test-esphome-radio-controls \
		$(BUILD)/test-esphome-remote-timer \
		$(BUILD)/test-audiod-review $(BUILD)/test-led-night-review $(BUILD)/test-led-room-light \
		$(BUILD)/mock-audio-adapter \
		$(BUILD)/test-voice-pipeline-restart \
		$(BUILD)/test-voice-whisper \
		$(BUILD)/test-service-env-isolation \
		$(BUILD)/test-service-cancel-linux \
		$(BUILD)/test-voice-pipeline-env-isolation \
		$(BUILD)/test-home-assistant-discovery \
		$(BUILD)/wake-adapter-client-arm32 \
		$(BUILD)/*.mww.arm.o $(BUILD)/wake_engine_mww.arm.o

# Runs the real HTTP request processor with isolated mock device operations.
$(BUILD)/test-setup-workers: tests/test_setup_workers.c src/http_server.c src/http_config_worker.inc $(filter-out $(BUILD)/main.o $(BUILD)/http_server.o,$(OBJECTS))
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< $(filter-out $(BUILD)/main.o $(BUILD)/http_server.o,$(OBJECTS)) $(LDFLAGS) $(WEB_TLS_LIBS) -lm -lpthread -o $@
