#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "common_config.h"
#include "discovery_helper.h"

#include <SDL.h>
#include <chiaki/common.h>
#include <chiaki/controller.h>
#include <chiaki/log.h>
#include <chiaki/session.h>
#include <chiaki/thread.h>
#include <getopt.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_running = 1;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

#define HAPTIC_RUMBLE_MIN_STRENGTH 100

typedef struct session_runtime_t {
    ChiakiMutex mutex;
    bool quit_received;
    bool connected;
    bool rumble_dirty;
    bool rumble_logged;
    bool haptics_logged;
    uint16_t rumble_left;
    uint16_t rumble_right;
    uint32_t rumble_duration_ms;
    ChiakiLog *log;
} SessionRuntime;

static void on_session_event(ChiakiEvent *event, void *user) {
    SessionRuntime *rt = (SessionRuntime *)user;
    switch (event->type) {
        case CHIAKI_EVENT_CONNECTED:
            CHIAKI_LOGI(rt->log, "Connected to PS5 Remote Play!");
            chiaki_mutex_lock(&rt->mutex);
            rt->connected = true;
            chiaki_mutex_unlock(&rt->mutex);
            break;
        case CHIAKI_EVENT_RUMBLE:
            chiaki_mutex_lock(&rt->mutex);
            rt->rumble_left = (uint16_t)event->rumble.left << 8;
            rt->rumble_right = (uint16_t)event->rumble.right << 8;
            rt->rumble_duration_ms = 3000;
            rt->rumble_dirty = true;
            if (!rt->rumble_logged && (event->rumble.left > 0 || event->rumble.right > 0)) {
                rt->rumble_logged = true;
                CHIAKI_LOGI(rt->log, "Receiving rumble events from PS5 (left=%u right=%u)",
                            event->rumble.left, event->rumble.right);
            }
            chiaki_mutex_unlock(&rt->mutex);
            break;
        case CHIAKI_EVENT_QUIT:
            CHIAKI_LOGW(rt->log, "Session quit: %s%s%s",
                        chiaki_quit_reason_string(event->quit.reason),
                        event->quit.reason_str ? " - " : "",
                        event->quit.reason_str ? event->quit.reason_str : "");
            chiaki_mutex_lock(&rt->mutex);
            rt->quit_received = true;
            rt->connected = false;
            chiaki_mutex_unlock(&rt->mutex);
            break;
        case CHIAKI_EVENT_LOGIN_PIN_REQUEST:
            CHIAKI_LOGE(rt->log, "PS5 requested a login PIN (not supported in headless mode).");
            break;
        default:
            break;
    }
}

static bool discard_video_sample_cb(uint8_t *buf, size_t buf_size, int32_t frames_lost, bool frame_recovered, void *user) {
    (void)buf;
    (void)buf_size;
    (void)frames_lost;
    (void)frame_recovered;
    (void)user;
    return true; // Pretend frame was consumed so PS5 doesn't flood IDR requests
}

static void discard_audio_header_cb(ChiakiAudioHeader *header, void *user) {
    (void)header;
    (void)user;
}

static void discard_audio_frame_cb(uint8_t *buf, size_t buf_size, void *user) {
    (void)buf;
    (void)buf_size;
    (void)user;
}

static void haptics_frame_cb(uint8_t *buf, size_t buf_size, void *user) {
    SessionRuntime *rt = (SessionRuntime *)user;
    const size_t sample_size = 2 * sizeof(int16_t);
    if (!buf || buf_size < sample_size || (buf_size % sample_size) != 0) {
        return;
    }

    size_t count = buf_size / sample_size;
    uint32_t sum_l = 0;
    uint32_t sum_r = 0;
    for (size_t i = 0; i < count; i++) {
        int16_t al = 0, ar = 0;
        memcpy(&al, buf + i * sample_size, sizeof(int16_t));
        memcpy(&ar, buf + i * sample_size + sizeof(int16_t), sizeof(int16_t));
        sum_l += (uint32_t)(al < 0 ? -al : al) * 2U;
        sum_r += (uint32_t)(ar < 0 ? -ar : ar) * 2U;
    }

    uint32_t avg_l = sum_l / (uint32_t)count;
    uint32_t avg_r = sum_r / (uint32_t)count;
    uint16_t left = (avg_l > HAPTIC_RUMBLE_MIN_STRENGTH) ? (uint16_t)(avg_l > UINT16_MAX ? UINT16_MAX : avg_l) : 0;
    uint16_t right = (avg_r > HAPTIC_RUMBLE_MIN_STRENGTH) ? (uint16_t)(avg_r > UINT16_MAX ? UINT16_MAX : avg_r) : 0;

    if (left == 0 && right == 0) {
        return;
    }

    chiaki_mutex_lock(&rt->mutex);
    rt->rumble_left = left;
    rt->rumble_right = right;
    rt->rumble_duration_ms = 250;
    rt->rumble_dirty = true;
    if (!rt->haptics_logged) {
        rt->haptics_logged = true;
        CHIAKI_LOGI(rt->log, "Receiving DualSense haptics from PS5 (left=%u right=%u)", left, right);
    }
    chiaki_mutex_unlock(&rt->mutex);
}

typedef struct active_input_t {
    SDL_GameController *gc;
    SDL_Joystick *joy; // Fallback when SDL_IsGameController is false
    SDL_Haptic *haptic;
    bool rumble_warned;
    SDL_JoystickID id;
} ActiveInput;

static void log_all_joysticks(void) {
    int n = SDL_NumJoysticks();
    printf("[I] SDL detected %d joystick(s)\n", n);
    for (int i = 0; i < n; i++) {
        char guid_str[64] = {0};
        SDL_JoystickGUID guid = SDL_JoystickGetDeviceGUID(i);
        SDL_JoystickGetGUIDString(guid, guid_str, sizeof(guid_str));
        const char *name = SDL_JoystickNameForIndex(i);
        bool is_gc = SDL_IsGameController(i) == SDL_TRUE;
        printf("[I]   [%d] name='%s' guid=%s gamecontroller=%s\n",
               i, name ? name : "(unknown)", guid_str, is_gc ? "yes" : "no (using raw joystick fallback)");
    }
}

static void init_haptic_fallback(ActiveInput *in, SDL_Joystick *joy, bool has_sdl_rumble) {
    in->haptic = NULL;
    in->rumble_warned = false;
    if (!has_sdl_rumble && joy && SDL_JoystickIsHaptic(joy)) {
        SDL_Haptic *h = SDL_HapticOpenFromJoystick(joy);
        if (h) {
            if (SDL_HapticRumbleInit(h) == 0) {
                in->haptic = h;
                printf("[I] Initialized SDL_Haptic rumble fallback\n");
            } else {
                SDL_HapticClose(h);
            }
        }
    }
}

static bool open_first_available_controller(ActiveInput *in) {
    int n = SDL_NumJoysticks();
    for (int i = 0; i < n; i++) {
        if (SDL_IsGameController(i)) {
            SDL_GameController *gc = SDL_GameControllerOpen(i);
            if (gc) {
                SDL_Joystick *joy = SDL_GameControllerGetJoystick(gc);
                in->gc = gc;
                in->joy = NULL;
                in->id = SDL_JoystickInstanceID(joy);
                bool has_rumble = SDL_GameControllerHasRumble(gc) == SDL_TRUE;
                init_haptic_fallback(in, joy, has_rumble);
                printf("[I] Opened GameController [%d]: %s (has_rumble=%s, haptic_fallback=%s)\n",
                       in->id, SDL_GameControllerName(gc),
                       has_rumble ? "yes" : "no",
                       in->haptic ? "yes" : "no");
                return true;
            }
        }
    }
    // Fallback: open first raw SDL_Joystick if no GameController mapping exists
    for (int i = 0; i < n; i++) {
        SDL_Joystick *joy = SDL_JoystickOpen(i);
        if (joy) {
            in->gc = NULL;
            in->joy = joy;
            in->id = SDL_JoystickInstanceID(joy);
            bool has_rumble = SDL_JoystickHasRumble(joy) == SDL_TRUE;
            init_haptic_fallback(in, joy, has_rumble);
            printf("[I] Opened raw Joystick [%d]: %s (axes=%d buttons=%d hats=%d has_rumble=%s haptic_fallback=%s)\n",
                   in->id, SDL_JoystickName(joy),
                   SDL_JoystickNumAxes(joy), SDL_JoystickNumButtons(joy), SDL_JoystickNumHats(joy),
                   has_rumble ? "yes" : "no",
                   in->haptic ? "yes" : "no");
            return true;
        }
    }
    return false;
}

static void close_active_input(ActiveInput *in) {
    if (in->haptic) {
        SDL_HapticClose(in->haptic);
        in->haptic = NULL;
    }
    if (in->gc) {
        SDL_GameControllerClose(in->gc);
        in->gc = NULL;
    }
    if (in->joy) {
        SDL_JoystickClose(in->joy);
        in->joy = NULL;
    }
    in->rumble_warned = false;
    in->id = -1;
}

static void read_raw_joystick_state(SDL_Joystick *joy, ChiakiControllerState *state) {
    int num_buttons = SDL_JoystickNumButtons(joy);
    uint32_t buttons = 0;
    if (num_buttons > 0 && SDL_JoystickGetButton(joy, 0)) buttons |= CHIAKI_CONTROLLER_BUTTON_CROSS;
    if (num_buttons > 1 && SDL_JoystickGetButton(joy, 1)) buttons |= CHIAKI_CONTROLLER_BUTTON_MOON;
    if (num_buttons > 2 && SDL_JoystickGetButton(joy, 2)) buttons |= CHIAKI_CONTROLLER_BUTTON_BOX;
    if (num_buttons > 3 && SDL_JoystickGetButton(joy, 3)) buttons |= CHIAKI_CONTROLLER_BUTTON_PYRAMID;
    if (num_buttons > 4 && SDL_JoystickGetButton(joy, 4)) buttons |= CHIAKI_CONTROLLER_BUTTON_L1;
    if (num_buttons > 5 && SDL_JoystickGetButton(joy, 5)) buttons |= CHIAKI_CONTROLLER_BUTTON_R1;
    if (num_buttons > 8 && SDL_JoystickGetButton(joy, 8)) buttons |= CHIAKI_CONTROLLER_BUTTON_L3;
    if (num_buttons > 9 && SDL_JoystickGetButton(joy, 9)) buttons |= CHIAKI_CONTROLLER_BUTTON_R3;
    if (num_buttons > 10 && SDL_JoystickGetButton(joy, 10)) buttons |= CHIAKI_CONTROLLER_BUTTON_PS;

    bool back = (num_buttons > 6 && SDL_JoystickGetButton(joy, 6));
    bool start = (num_buttons > 7 && SDL_JoystickGetButton(joy, 7));
    if (back && start) {
        buttons |= CHIAKI_CONTROLLER_BUTTON_TOUCHPAD;
    } else {
        if (back) buttons |= CHIAKI_CONTROLLER_BUTTON_SHARE;
        if (start) buttons |= CHIAKI_CONTROLLER_BUTTON_OPTIONS;
    }

    if (SDL_JoystickNumHats(joy) > 0) {
        Uint8 hat = SDL_JoystickGetHat(joy, 0);
        if (hat & SDL_HAT_UP) buttons |= CHIAKI_CONTROLLER_BUTTON_DPAD_UP;
        if (hat & SDL_HAT_DOWN) buttons |= CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN;
        if (hat & SDL_HAT_LEFT) buttons |= CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT;
        if (hat & SDL_HAT_RIGHT) buttons |= CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT;
    }

    state->buttons = buttons;

    int num_axes = SDL_JoystickNumAxes(joy);
    if (num_axes >= 2) {
        state->left_x = SDL_JoystickGetAxis(joy, 0);
        state->left_y = SDL_JoystickGetAxis(joy, 1);
    }
    if (num_axes >= 5) {
        // Common Linux gamepad layout: 0/1=LX/LY, 2=LT, 3/4=RX/RY, 5=RT
        Sint16 lt = SDL_JoystickGetAxis(joy, 2);
        state->l2_state = (uint8_t)(((int32_t)lt + 32768) >> 8);
        state->right_x = SDL_JoystickGetAxis(joy, 3);
        state->right_y = SDL_JoystickGetAxis(joy, 4);
        if (num_axes >= 6) {
            Sint16 rt = SDL_JoystickGetAxis(joy, 5);
            state->r2_state = (uint8_t)(((int32_t)rt + 32768) >> 8);
        }
    } else if (num_axes >= 4) {
        state->right_x = SDL_JoystickGetAxis(joy, 2);
        state->right_y = SDL_JoystickGetAxis(joy, 3);
    }
}

static void read_sdl_controller_state(const ActiveInput *in, ChiakiControllerState *state) {
    chiaki_controller_state_set_idle(state);
    if (in->joy) {
        read_raw_joystick_state(in->joy, state);
        return;
    }
    SDL_GameController *gc = in->gc;
    if (!gc) {
        return;
    }

    uint32_t buttons = 0;
    if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_A)) buttons |= CHIAKI_CONTROLLER_BUTTON_CROSS;
    if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_B)) buttons |= CHIAKI_CONTROLLER_BUTTON_MOON;
    if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_X)) buttons |= CHIAKI_CONTROLLER_BUTTON_BOX;
    if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_Y)) buttons |= CHIAKI_CONTROLLER_BUTTON_PYRAMID;

    if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_LEFT)) buttons |= CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT;
    if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) buttons |= CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT;
    if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_UP)) buttons |= CHIAKI_CONTROLLER_BUTTON_DPAD_UP;
    if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_DOWN)) buttons |= CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN;

    if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_LEFTSHOULDER)) buttons |= CHIAKI_CONTROLLER_BUTTON_L1;
    if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) buttons |= CHIAKI_CONTROLLER_BUTTON_R1;
    if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_LEFTSTICK)) buttons |= CHIAKI_CONTROLLER_BUTTON_L3;
    if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_RIGHTSTICK)) buttons |= CHIAKI_CONTROLLER_BUTTON_R3;
    if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_GUIDE)) buttons |= CHIAKI_CONTROLLER_BUTTON_PS;
    if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_TOUCHPAD)) buttons |= CHIAKI_CONTROLLER_BUTTON_TOUCHPAD;

    bool back = SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_BACK) != 0;
    bool start = SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_START) != 0;
    if (back && start) {
        // Button combo for 3rd-party controllers lacking a physical touchpad
        buttons |= CHIAKI_CONTROLLER_BUTTON_TOUCHPAD;
    } else {
        if (back) buttons |= CHIAKI_CONTROLLER_BUTTON_SHARE;
        if (start) buttons |= CHIAKI_CONTROLLER_BUTTON_OPTIONS;
    }

    state->buttons = buttons;

    Sint16 l2 = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
    Sint16 r2 = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
    state->l2_state = (l2 > 0) ? (uint8_t)(l2 >> 7) : 0;
    state->r2_state = (r2 > 0) ? (uint8_t)(r2 >> 7) : 0;

    state->left_x = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_LEFTX);
    state->left_y = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_LEFTY);
    state->right_x = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_RIGHTX);
    state->right_y = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_RIGHTY);
}

static void pump_sdl_events(ActiveInput *in) {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_JOYDEVICEADDED) {
            int idx = ev.jdevice.which;
            printf("[I] Joystick hotplugged at index %d: '%s' (gamecontroller=%s)\n",
                   idx,
                   SDL_JoystickNameForIndex(idx) ? SDL_JoystickNameForIndex(idx) : "(unknown)",
                   SDL_IsGameController(idx) ? "yes" : "no");
            if (!in->gc && !in->joy) {
                open_first_available_controller(in);
            }
        } else if (ev.type == SDL_JOYDEVICEREMOVED) {
            if ((in->gc || in->joy) && ev.jdevice.which == in->id) {
                printf("[I] Controller disconnected [%d]\n", in->id);
                close_active_input(in);
                open_first_available_controller(in);
            }
        }
    }
}

static void sleep_interruptible_ms(unsigned int ms) {
    unsigned int elapsed = 0;
    while (g_running && elapsed < ms) {
        unsigned int chunk = (ms - elapsed > 200) ? 200 : (ms - elapsed);
        usleep((useconds_t)chunk * 1000);
        elapsed += chunk;
    }
}

static void print_usage(const char *prog) {
    printf("Usage: %s [options]\n"
           "Options:\n"
           "  -c, --config <path>      Path to config.json (default: %s or $CHIAKI_CONFIG)\n"
           "  -i, --interface <name>   Network interface for PS5 discovery (e.g. eth0, or $CHIAKI_INTERFACE)\n"
           "  -v, --verbose            Enable verbose chiaki-lib logging\n"
           "  -t, --test-rumble        Pulse controller rumble for 300ms on startup and exit\n"
           "  -n, --no-rumble          Disable rumble output (useful if a 2.4GHz dongle stalls on HID OUT)\n"
           "      --help               Show this help\n",
           prog, DEFAULT_CONFIG_PATH);
}

int main(int argc, char *argv[]) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    const char *config_path = getenv("CHIAKI_CONFIG");
    if (!config_path || config_path[0] == '\0') {
        config_path = DEFAULT_CONFIG_PATH;
    }
    const char *iface_opt = getenv("CHIAKI_INTERFACE");
    bool verbose = false;
    bool test_rumble = false;
    bool no_rumble = false;

    static struct option long_opts[] = {
        { "config", required_argument, 0, 'c' },
        { "interface", required_argument, 0, 'i' },
        { "verbose", no_argument, 0, 'v' },
        { "test-rumble", no_argument, 0, 't' },
        { "no-rumble", no_argument, 0, 'n' },
        { "help", no_argument, 0, 'h' },
        { 0, 0, 0, 0 }
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "c:i:vtnh", long_opts, NULL)) != -1) {
        switch (opt) {
            case 'c':
                config_path = optarg;
                break;
            case 'i':
                iface_opt = optarg;
                break;
            case 'v':
                verbose = true;
                break;
            case 't':
                test_rumble = true;
                break;
            case 'n':
                no_rumble = true;
                break;
            default:
                print_usage(argv[0]);
                return (opt == 'h') ? 0 : 1;
        }
    }

    struct sigaction sa = {0};
    sa.sa_handler = handle_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    AppConfig cfg;
    if (app_config_load(config_path, &cfg) != 0) {
        fprintf(stderr, "Cannot start without valid config at '%s'. Run chiaki-auth first.\n", config_path);
        return 1;
    }

    const char *env_host = getenv("CHIAKI_HOST");
    if (env_host && env_host[0] != '\0') {
        snprintf(cfg.host, sizeof(cfg.host), "%s", env_host);
    }
    if (iface_opt && iface_opt[0] != '\0') {
        snprintf(cfg.iface, sizeof(cfg.iface), "%s", iface_opt);
    }

    if (chiaki_lib_init() != CHIAKI_ERR_SUCCESS) {
        fprintf(stderr, "chiaki_lib_init failed\n");
        return 1;
    }

    uint32_t log_mask = CHIAKI_LOG_INFO | CHIAKI_LOG_WARNING | CHIAKI_LOG_ERROR;
    if (verbose) {
        log_mask |= CHIAKI_LOG_VERBOSE | CHIAKI_LOG_DEBUG;
    }
    ChiakiLog log;
    chiaki_log_init(&log, log_mask, chiaki_log_cb_print, NULL);

    // Initialize SDL2 headlessly
    setenv("SDL_VIDEODRIVER", "dummy", 0);
    setenv("SDL_AUDIODRIVER", "dummy", 0);
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");

    if (SDL_Init(SDL_INIT_GAMECONTROLLER | SDL_INIT_HAPTIC | SDL_INIT_EVENTS) != 0) {
        if (SDL_Init(SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) {
            fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
            return 1;
        }
    }

    // Avoid queuing 1000Hz+ motion/button events; we read the latest state directly
    SDL_EventState(SDL_JOYAXISMOTION, SDL_IGNORE);
    SDL_EventState(SDL_JOYBALLMOTION, SDL_IGNORE);
    SDL_EventState(SDL_JOYHATMOTION, SDL_IGNORE);
    SDL_EventState(SDL_JOYBUTTONDOWN, SDL_IGNORE);
    SDL_EventState(SDL_JOYBUTTONUP, SDL_IGNORE);
    SDL_EventState(SDL_CONTROLLERAXISMOTION, SDL_IGNORE);
    SDL_EventState(SDL_CONTROLLERBUTTONDOWN, SDL_IGNORE);
    SDL_EventState(SDL_CONTROLLERBUTTONUP, SDL_IGNORE);

    if (access("/data/gamecontrollerdb.txt", R_OK) == 0) {
        int added = SDL_GameControllerAddMappingsFromFile("/data/gamecontrollerdb.txt");
        CHIAKI_LOGI(&log, "Loaded %d custom SDL controller mappings from /data/gamecontrollerdb.txt", added);
    }

    ActiveInput active_in = {0};
    active_in.id = -1;
    log_all_joysticks();
    if (!open_first_available_controller(&active_in)) {
        CHIAKI_LOGI(&log, "No controller attached yet; waiting for hotplug...");
    }

    if (test_rumble) {
        if (!active_in.gc && !active_in.joy) {
            fprintf(stderr, "No controller attached for rumble test.\n");
            SDL_Quit();
            return 1;
        }
        int rc = active_in.gc ? SDL_GameControllerRumble(active_in.gc, 0xFFFF, 0xFFFF, 300)
                              : SDL_JoystickRumble(active_in.joy, 0xFFFF, 0xFFFF, 300);
        printf("[I] Test rumble rc=%d (%s)\n", rc, rc == 0 ? "ok" : SDL_GetError());
        SDL_Delay(350);
        close_active_input(&active_in);
        SDL_Quit();
        return (rc == 0) ? 0 : 1;
    }

    CHIAKI_LOGI(&log, "Headless Chiaki Controller started (console: '%s', host: '%s', iface: '%s')",
                cfg.server_nickname[0] ? cfg.server_nickname : "PS5",
                cfg.host[0] ? cfg.host : "auto-discover",
                cfg.iface[0] ? cfg.iface : "any");

    int last_poll_state = -2;
    while (g_running) {
        pump_sdl_events(&active_in);

        DiscoveredConsole console = {0};
        int found = discover_ps5_consoles(&log, cfg.host, cfg.iface, 1500, &console, 1);
        if (found <= 0 || console.state != CHIAKI_DISCOVERY_HOST_STATE_READY) {
            int cur_poll_state = (found <= 0) ? -1 : (int)console.state;
            if (cur_poll_state != last_poll_state) {
                if (found <= 0) {
                    CHIAKI_LOGI(&log, "Waiting for PS5 on LAN (no response yet)...");
                } else {
                    CHIAKI_LOGI(&log, "PS5 '%s' at %s is in state %s; waiting for READY...",
                                console.host_name[0] ? console.host_name : "PS5",
                                console.host_addr,
                                chiaki_discovery_host_state_string(console.state));
                }
                last_poll_state = cur_poll_state;
            }
            sleep_interruptible_ms(3000);
            continue;
        }
        last_poll_state = (int)console.state;

        CHIAKI_LOGI(&log, "PS5 '%s' is READY at %s; starting Remote Play session...",
                    console.host_name[0] ? console.host_name : "PS5", console.host_addr);

        ChiakiConnectInfo connect_info = {0};
        connect_info.ps5 = cfg.ps5;
        connect_info.host = console.host_addr;
        memcpy(connect_info.regist_key, cfg.regist_key, sizeof(connect_info.regist_key));
        memcpy(connect_info.morning, cfg.rp_key, sizeof(connect_info.morning));
        memcpy(connect_info.psn_account_id, cfg.psn_account_id, sizeof(connect_info.psn_account_id));

        chiaki_connect_video_profile_preset(&connect_info.video_profile,
                                            CHIAKI_VIDEO_RESOLUTION_PRESET_360p,
                                            CHIAKI_VIDEO_FPS_PRESET_30);
        connect_info.video_profile_auto_downgrade = true;
        connect_info.audio_video_disabled = CHIAKI_AUDIO_VIDEO_DISABLED;
        connect_info.enable_keyboard = false;
        connect_info.enable_dualsense = cfg.ps5;

        SessionRuntime rt = {0};
        rt.log = &log;
        chiaki_mutex_init(&rt.mutex, false);

        ChiakiSession session;
        ChiakiErrorCode err = chiaki_session_init(&session, &connect_info, &log);
        if (err != CHIAKI_ERR_SUCCESS) {
            CHIAKI_LOGE(&log, "chiaki_session_init failed: %s", chiaki_error_string(err));
            chiaki_mutex_fini(&rt.mutex);
            sleep_interruptible_ms(3000);
            continue;
        }

        ChiakiAudioSink dummy_audio = {0};
        dummy_audio.header_cb = discard_audio_header_cb;
        dummy_audio.frame_cb = discard_audio_frame_cb;

        ChiakiAudioSink haptics_sink = {0};
        haptics_sink.user = &rt;
        haptics_sink.header_cb = discard_audio_header_cb;
        haptics_sink.frame_cb = haptics_frame_cb;

        chiaki_session_set_event_cb(&session, on_session_event, &rt);
        chiaki_session_set_video_sample_cb(&session, discard_video_sample_cb, NULL);
        chiaki_session_set_audio_sink(&session, &dummy_audio);
        if (cfg.ps5) {
            chiaki_session_set_haptics_sink(&session, &haptics_sink);
        }

        err = chiaki_session_start(&session);
        if (err != CHIAKI_ERR_SUCCESS) {
            CHIAKI_LOGE(&log, "chiaki_session_start failed: %s", chiaki_error_string(err));
            chiaki_session_fini(&session);
            chiaki_mutex_fini(&rt.mutex);
            sleep_interruptible_ms(3000);
            continue;
        }

        ChiakiControllerState prev_state;
        chiaki_controller_state_set_idle(&prev_state);
        unsigned int idle_ticks = 0;
        Uint32 last_rumble_ms = 0;
        uint16_t last_r_left = 0;
        uint16_t last_r_right = 0;

        while (g_running) {
            chiaki_mutex_lock(&rt.mutex);
            bool quit_now = rt.quit_received;
            bool rumble_dirty = rt.rumble_dirty;
            uint16_t r_left = rt.rumble_left;
            uint16_t r_right = rt.rumble_right;
            uint32_t r_dur = rt.rumble_duration_ms;
            rt.rumble_dirty = false;
            chiaki_mutex_unlock(&rt.mutex);

            if (quit_now) {
                break;
            }

            pump_sdl_events(&active_in);

            Uint32 now_ms = SDL_GetTicks();
            if (!no_rumble && rumble_dirty &&
                (r_left != last_r_left || r_right != last_r_right) &&
                (now_ms - last_rumble_ms >= 40 || (r_left == 0 && r_right == 0))) {
                last_rumble_ms = now_ms;
                last_r_left = r_left;
                last_r_right = r_right;
                CHIAKI_LOGV(&log, "Rumble: left=%u right=%u dur=%u", r_left, r_right, r_dur);
                int r_rc = 0;
                if (active_in.gc) {
                    r_rc = SDL_GameControllerRumble(active_in.gc, r_left, r_right, r_dur);
                } else if (active_in.joy) {
                    r_rc = SDL_JoystickRumble(active_in.joy, r_left, r_right, r_dur);
                }
                if (r_rc != 0 && active_in.haptic) {
                    float strength = (float)(r_left > r_right ? r_left : r_right) / 65535.0f;
                    if (strength <= 0.0f) {
                        r_rc = SDL_HapticRumbleStop(active_in.haptic);
                    } else {
                        r_rc = SDL_HapticRumblePlay(active_in.haptic, strength, r_dur);
                    }
                }
                if (r_rc != 0 && !active_in.rumble_warned) {
                    CHIAKI_LOGW(&log, "Rumble failed on controller: %s", SDL_GetError());
                    active_in.rumble_warned = true;
                }
            }

            ChiakiControllerState cur_state;
            read_sdl_controller_state(&active_in, &cur_state);

            if (!chiaki_controller_state_equals(&cur_state, &prev_state) || idle_ticks >= 50) {
                if (verbose && !chiaki_controller_state_equals(&cur_state, &prev_state)) {
                    CHIAKI_LOGV(&log, "Input buttons=0x%08x L2=%u R2=%u L=(%d,%d) R=(%d,%d)",
                                cur_state.buttons, cur_state.l2_state, cur_state.r2_state,
                                cur_state.left_x, cur_state.left_y, cur_state.right_x, cur_state.right_y);
                }
                chiaki_session_set_controller_state(&session, &cur_state);
                prev_state = cur_state;
                idle_ticks = 0;
            } else {
                idle_ticks++;
            }

            SDL_Delay(1); // ~1000 Hz controller polling
        }

        CHIAKI_LOGI(&log, "Stopping Remote Play session...");
        chiaki_session_stop(&session);
        chiaki_session_join(&session);
        chiaki_session_fini(&session);
        chiaki_mutex_fini(&rt.mutex);

        if (g_running) {
            sleep_interruptible_ms(2000);
        }
    }

    close_active_input(&active_in);
    SDL_Quit();
    return 0;
}
