#ifdef MD_HAVE_VIEWER_TERMINAL
#include "terminal_view.h"
#endif
/*
 * metadesk — ui.cpp
 * Dear ImGui overlay for the human client.
 *
 * Renders a translucent stats panel on top of the video frame using
 * ImGui with the SDL2 + SDL_Renderer backends. The overlay shows:
 *   - Connection status (connected/disconnected)
 *   - Latency breakdown (encode, decode, RTT, total)
 *   - FPS counter and bitrate
 *   - Encoder name (NVENC/x264)
 *   - Disconnect button
 *
 * Toggle visibility with F1.
 *
 * The overlay consumes minimal CPU: ImGui only draws when visible,
 * and the stats window uses fixed-size layout to avoid per-frame
 * text measurement.
 */
#include "ui.h"
#include "overlay_font.h"

#include <imgui.h>
#include <backends/imgui_impl_sdl2.h>
#include <backends/imgui_impl_sdlrenderer2.h>

#include <SDL2/SDL.h>
#include "session.h"
#include <jansson.h>

#include <cstdlib>
#include <cstdio>
#include <cstring>

/* ── Overlay state ───────────────────────────────────────────── */

struct MdOverlay {
    bool           visible;
    MdOverlayAction action;
    bool quick_open;
    char quick_pin[65];
    char file_root[33], file_path[1025];
    char file_source[256];          /* last prepared upload, for prefill */
    char file_local[1025], file_save_to[1025]; /* typed local paths */
    MdOverlayAction shortcut;       /* file shortcut, resolved against stats */
    char output[32];
    bool output_changed;
    MdQuality quality;
    bool quality_changed;
    int quality_width, quality_height, quality_bitrate, quality_fps;
    SDL_Window    *window;
    SDL_Renderer  *renderer;

    /* Smoothed stats for display (avoid jitter) */
    float          smooth_latency;
    float          smooth_encode;
    float          smooth_decode;
    float          smooth_rtt;
    float          smooth_fps;
    float          smooth_bitrate;
};

/* Exponential moving average smoothing factor */
static constexpr float SMOOTH_ALPHA = 0.1f;

static float smooth(float prev, float curr) {
    if (prev <= 0.0f) return curr;
    return prev * (1.0f - SMOOTH_ALPHA) + curr * SMOOTH_ALPHA;
}

/* Draw the finished ImGui frame.
 *
 * The renderer is already at the HiDPI scale (set by md_renderer_begin_frame),
 * so the SDLRenderer2 backend passes vertex positions in logical points and
 * SDL scales them to pixels — the same coordinate space ImGui uses for layout
 * and mouse hit-testing. Do NOT change the scale here: resetting it would put
 * the overlay's drawn geometry and its hit-testing in different spaces and
 * break dragging.
 *
 * No present here either: the caller draws the video first
 * (md_renderer_begin_frame), then the overlay, then presents once
 * (md_renderer_end_frame) — one present per frame, no flip-book trails. */
static void render_draw_data(MdOverlay *o) {
    ImGui::Render();
    ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData());
}

/* ── Public API ──────────────────────────────────────────────── */

extern "C" {

MdOverlay *md_overlay_create(void *sdl_window, void *sdl_renderer) {
    if (!sdl_window || !sdl_renderer)
        return nullptr;

    auto *o = static_cast<MdOverlay *>(std::calloc(1, sizeof(MdOverlay)));
    if (!o) return nullptr;

    o->window   = static_cast<SDL_Window *>(sdl_window);
    o->renderer = static_cast<SDL_Renderer *>(sdl_renderer);
    o->visible  = true;

    /* Create ImGui context */
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();

    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    md_overlay_font_build(io.Fonts);

    /* Dark theme with transparency */
    ImGui::StyleColorsDark();
    ImGuiStyle &style = ImGui::GetStyle();
    style.WindowRounding    = 6.0f;
    style.FrameRounding     = 4.0f;
    style.GrabRounding      = 4.0f;
    style.Alpha             = 0.85f;
    style.WindowBorderSize  = 1.0f;
    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.06f, 0.06f, 0.10f, 0.85f);
    style.Colors[ImGuiCol_Border]   = ImVec4(0.3f, 0.3f, 0.5f, 0.5f);

    /* Initialize backends */
    ImGui_ImplSDL2_InitForSDLRenderer(o->window, o->renderer);
    ImGui_ImplSDLRenderer2_Init(o->renderer);

    fprintf(stderr, "overlay: Dear ImGui %s initialized\n", IMGUI_VERSION);
    return o;
}

void md_overlay_new_frame(MdOverlay *o) {
    if (!o) return;

    /* Events arrive via md_overlay_handle_sdl_event() from the
     * renderer's single pump — no second consumer of the SDL queue. */
    ImGui_ImplSDLRenderer2_NewFrame();
    ImGui_ImplSDL2_NewFrame();
    ImGui::NewFrame();
}

#ifdef __APPLE__
#define MD_FILE_SHORTCUT_MOD KMOD_GUI
#define MD_FILE_SHORTCUT_PREFIX "Cmd+Shift+"
#else
#define MD_FILE_SHORTCUT_MOD KMOD_CTRL
#define MD_FILE_SHORTCUT_PREFIX "Ctrl+Shift+"
#endif

static MdOverlayAction file_shortcut(const MdOverlay *o, const SDL_Event *ev) {
    if (!o || !o->visible || (ev->type != SDL_KEYDOWN && ev->type != SDL_KEYUP)) return MD_OVERLAY_NONE;
    unsigned mod = ev->key.keysym.mod;
    if (!(mod & MD_FILE_SHORTCUT_MOD) || !(mod & KMOD_SHIFT) || (mod & KMOD_ALT)) return MD_OVERLAY_NONE;
    if (ev->key.keysym.sym == SDLK_o) return MD_OVERLAY_FILE_CHOOSE;
    if (ev->key.keysym.sym == SDLK_s) return MD_OVERLAY_FILE_RECEIVE;
    return MD_OVERLAY_NONE;
}

bool md_overlay_local_key(const MdOverlay *o, const void *event) {
    const SDL_Event *ev = static_cast<const SDL_Event *>(event);
    if (ev->type != SDL_KEYDOWN && ev->type != SDL_KEYUP) return false;
    return ev->key.keysym.sym == SDLK_F1 || ev->key.keysym.sym == SDLK_ESCAPE ||
        file_shortcut(o, ev) != MD_OVERLAY_NONE;
}

bool md_overlay_handle_sdl_event(MdOverlay *o, void *event) {
    if (!o || !event) return false;

    SDL_Event *ev = static_cast<SDL_Event *>(event);
    bool local = md_overlay_local_key(o, ev);
    MdOverlayAction shortcut = file_shortcut(o, ev);
    if (shortcut != MD_OVERLAY_NONE) {
        if (ev->type == SDL_KEYDOWN && !ev->key.repeat) o->shortcut = shortcut;
        return true; /* not an ImGui keystroke either */
    }
    ImGui_ImplSDL2_ProcessEvent(ev);

    /* F1 toggles overlay visibility */
    if (ev->type == SDL_KEYDOWN &&
        ev->key.keysym.sym == SDLK_F1 &&
        !ev->key.repeat) {
        o->visible = !o->visible;
    }
    if (ev->type == SDL_KEYDOWN && ev->key.keysym.sym == SDLK_ESCAPE && !ev->key.repeat)
        o->visible = true; /* Escape opens controls, never silently quits. */
    return local;
}

const char *md_client_phase_label(MdClientPhase phase) {
    switch (phase) {
    case MD_CLIENT_RESOLVE: return "Verifying saved host identity";
    case MD_CLIENT_RELAY: return "Connecting to signaling relays";
    case MD_CLIENT_FIPS: return "FIPS readiness / route";
    case MD_CLIENT_NEGOTIATING: return "Negotiating (relay / authorization)";
    case MD_CLIENT_CONNECTING: return "Connecting";
    case MD_CLIENT_BINDING: return "Verifying session binding";
    case MD_CLIENT_STREAMING: return "Streaming";
    case MD_CLIENT_BACKOFF: return "Reconnect countdown";
    default: return "Disconnected";
    }
}
const char *md_client_error_label(MdClientError error) {
    switch (error) {
    case MD_CLIENT_ERROR_RESOLVE: return "Saved host identity";
    case MD_CLIENT_ERROR_RELAY: return "Signaling relays";
    case MD_CLIENT_ERROR_FIPS: return "FIPS route / daemon";
    case MD_CLIENT_ERROR_ADMISSION: return "Session authorization / relay";
    case MD_CLIENT_ERROR_TRANSPORT: return "Transport connection";
    case MD_CLIENT_ERROR_BINDING: return "Session binding / ACK";
    default: return "None";
    }
}
MdOverlayAction md_overlay_take_action(MdOverlay *o) {
    if (!o) return MD_OVERLAY_NONE;
    MdOverlayAction action = o->action;
    o->action = MD_OVERLAY_NONE;
    if (action == MD_OVERLAY_DISCONNECT || action == MD_OVERLAY_QUIT) o->quick_open = false;
    return action;
}

void md_overlay_take_host(MdOverlay *o, char pin[65]) {
    std::memcpy(pin, o->quick_pin, sizeof(o->quick_pin));
    std::memset(o->quick_pin, 0, sizeof(o->quick_pin));
}

void md_overlay_file_target(MdOverlay *o, char root[33], char path[1025]) {
    std::memcpy(root, o->file_root, sizeof(o->file_root));
    std::memcpy(path, o->file_path, sizeof(o->file_path));
}

void md_overlay_file_prefill(MdOverlay *o, const char *root, const char *path) {
    if (!o) return;
    if (root && !o->file_root[0]) std::snprintf(o->file_root, sizeof(o->file_root), "%s", root);
    if (path && !o->file_path[0]) std::snprintf(o->file_path, sizeof(o->file_path), "%s", path);
}

void md_overlay_file_local(MdOverlay *o, char local[1025], char save_to[1025]) {
    std::memcpy(local, o->file_local, sizeof(o->file_local));
    std::memcpy(save_to, o->file_save_to, sizeof(o->file_save_to));
}

void md_overlay_file_local_prefill(MdOverlay *o, const char *local, const char *save_to) {
    if (!o) return;
    if (local && !o->file_local[0]) std::snprintf(o->file_local, sizeof(o->file_local), "%s", local);
    if (save_to && !o->file_save_to[0])
        std::snprintf(o->file_save_to, sizeof(o->file_save_to), "%s", save_to);
}

/* The typed-path fallback: always present, so a desktop without a portal or
 * a failing native chooser still has a non-drag way in both directions. */
static void render_typed_paths(MdOverlay *o, const MdOverlayStats *stats, bool target) {
    if (stats->file_typed_hint) {
        ImGui::PushStyleColor(ImGuiCol_Text, stats->file_chooser_unavailable ?
            ImVec4(1.0f, 0.8f, 0.3f, 1.0f) : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 360.0f);
        ImGui::TextUnformatted(stats->file_typed_hint);
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    if (stats->file_write) {
        ImGui::InputText("Local file", o->file_local, sizeof(o->file_local));
        ImGui::BeginDisabled(!o->file_root[0] || !o->file_local[0]);
        if (ImGui::Button("Send##typed")) o->action = MD_OVERLAY_FILE_SEND_LOCAL;
        ImGui::EndDisabled();
    }
    if (stats->file_read) {
        ImGui::InputText("Save to", o->file_save_to, sizeof(o->file_save_to));
        ImGui::BeginDisabled(!target || !o->file_save_to[0]);
        if (ImGui::Button("Receive##typed")) o->action = MD_OVERLAY_FILE_RECEIVE_LOCAL;
        ImGui::EndDisabled();
    }
}

void md_overlay_reset_session(MdOverlay *o) {
    if (!o) return;
    o->output_changed = o->quality_changed = false;
    o->quality_width = o->quality_height = o->quality_bitrate = o->quality_fps = 0;
    o->smooth_latency = o->smooth_encode = o->smooth_decode = o->smooth_rtt = 0;
    o->smooth_fps = o->smooth_bitrate = 0;
}

static void close_quick_connect(MdOverlay *o) {
    if (!o->quick_open) return;
    o->quick_open = false;
    if (o->action == MD_OVERLAY_NONE) o->action = MD_OVERLAY_CLOSE_HOSTS;
}

static void render_quick_connect(MdOverlay *o, const MdOverlayStats *stats) {
    if (!stats->quick_available) { close_quick_connect(o); return; }
    ImGui::BeginDisabled(!o->quick_open && stats->quick_loading);
    if (ImGui::Button(o->quick_open ? "Close quick connect" : "Quick connect")) {
        if (o->quick_open) close_quick_connect(o);
        else { o->quick_open = true; o->action = MD_OVERLAY_LOAD_HOSTS; }
    }
    ImGui::EndDisabled();
    if (!o->quick_open) return;
    if (stats->quick_loading || o->action == MD_OVERLAY_LOAD_HOSTS) {
        ImGui::TextUnformatted("Reading saved hosts...");
        return;
    }
    if (!stats->quick_hosts) {
        ImGui::TextWrapped("Saved hosts unavailable. Check the client signer and address book.");
        return;
    }
    if (!json_array_size(stats->quick_hosts)) {
        ImGui::TextUnformatted("No saved favorites or recent hosts.");
        return;
    }
    if (stats->quick_configured)
        ImGui::TextUnformatted("Choose a host to connect to:");
    else
        ImGui::TextWrapped("Start with a configured --relay to connect to saved hosts.");
    ImGui::BeginChild("quick-hosts", ImVec2(0, 180), true);
    int group = -1;
    for (size_t i = 0; i < json_array_size(stats->quick_hosts); ++i) {
        const json_t *row = json_array_get(stats->quick_hosts, i);
        const char *pin = json_string_value(json_object_get(row, "pubkey"));
        const char *label = json_string_value(json_object_get(row, "label"));
        const char *alias = json_string_value(json_object_get(row, "nip05"));
        int favorite = json_is_true(json_object_get(row, "favorite"));
        if (favorite != group) {
            ImGui::Separator();
            ImGui::TextUnformatted(favorite ? "Favorites" : "Recent hosts");
            group = favorite;
        }
        bool active = stats->connected && stats->current_pin && !std::strcmp(pin, stats->current_pin);
        ImGui::PushID(pin);
        // Draw untrusted labels as text, not as ImGui identifiers.
        ImVec2 pos = ImGui::GetCursorScreenPos();
        bool disabled = active || !stats->quick_configured;
        if (ImGui::Selectable("##connect", active, disabled ? ImGuiSelectableFlags_Disabled : 0,
                              ImVec2(0, 2 * ImGui::GetTextLineHeightWithSpacing()))) {
            std::memcpy(o->quick_pin, pin, sizeof(o->quick_pin));
            o->action = MD_OVERLAY_SWITCH_HOST;
            o->quick_open = false;
        }
        ImVec2 next = ImGui::GetCursorScreenPos();
        ImGui::SetCursorScreenPos(pos);
        const char *title = label && *label ? label : alias && *alias ? alias : "Saved host";
        ImGui::TextUnformatted(title, title + std::strcspn(title, "\r\n"));
        ImGui::Text("%.4s %.4s %.4s %.4s%s", pin, pin+4, pin+8, pin+12, active ? " - connected" : "");
        ImGui::SetCursorScreenPos(next);
        ImGui::PopID();
    }
    ImGui::EndChild();
}

void md_overlay_render(MdOverlay *o, const MdOverlayStats *stats) {
    if (!o || !stats) {
        /* Still need to end the frame even if not rendering stats */
        if (o) {
            ImGui::EndFrame();
        }
        return;
    }

    if (!stats->connected) o->visible = true;
    if (!o->visible) {
        close_quick_connect(o);
        o->shortcut = MD_OVERLAY_NONE;
        /* Render a minimal "F1 for stats" hint in the corner */
        ImGui::SetNextWindowPos(ImVec2(10, 10));
        ImGui::SetNextWindowBgAlpha(0.3f);
        ImGui::Begin("##hint", nullptr,
                     ImGuiWindowFlags_NoDecoration |
                     ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoFocusOnAppearing |
                     ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoMove);
        ImGui::TextColored(ImVec4(0.5f, 0.5f, 0.7f, 0.6f), "F1: stats");
        ImGui::End();

#ifdef MD_HAVE_VIEWER_TERMINAL
        if (stats->terminal) md_terminal_draw(stats->terminal);
#endif
        render_draw_data(o);
        return;
    }

    /* Smooth stats to avoid jitter */
    o->smooth_latency = smooth(o->smooth_latency, stats->latency_ms);
    o->smooth_encode  = smooth(o->smooth_encode,  stats->encode_ms);
    o->smooth_decode  = smooth(o->smooth_decode,  stats->decode_ms);
    o->smooth_rtt     = smooth(o->smooth_rtt,     stats->rtt_ms);
    o->smooth_fps     = smooth(o->smooth_fps,     (float)stats->fps);
    o->smooth_bitrate = smooth(o->smooth_bitrate, stats->bitrate_mbps);

    /* Position in top-left corner */
    ImGui::SetNextWindowPos(ImVec2(10, 10), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(260, 0), ImGuiCond_FirstUseEver);

    ImGui::Begin("metadesk", nullptr,
                 ImGuiWindowFlags_NoResize |
                 ImGuiWindowFlags_NoCollapse |
                 ImGuiWindowFlags_AlwaysAutoResize);

    /* ── Connection status ───────────────────────────────── */
    if (stats->connected) {
        ImGui::TextColored(ImVec4(0.2f, 0.9f, 0.2f, 1.0f),
                           "[+] Connected");
    } else if (stats->reconnecting) {
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.2f, 1.0f),
                           "[-] Disconnected - reconnecting...");
        if (stats->reconnect_delay_ms > 0) {
            ImGui::TextColored(ImVec4(0.8f, 0.7f, 0.5f, 1.0f),
                               "Next retry in %.1fs",
                               (float)stats->reconnect_delay_ms / 1000.0f);
        }
    } else {
        ImGui::TextColored(ImVec4(0.9f, 0.2f, 0.2f, 1.0f),
                           "[-] Disconnected");
    }

    if (stats->connected && stats->outputs && stats->outputs->count && ImGui::CollapsingHeader("Displays")) {
        const MdCaptureOutputs *outputs=stats->outputs;
        if (!outputs->switch_supported || !(stats->granted_caps & MD_CAP_MONITOR))
            ImGui::TextWrapped("Switching unavailable: requires monitor grant; Linux portals require new local consent.");
        for (size_t i=0;i<outputs->count;i++) {
            const MdCaptureOutput *item=&outputs->items[i];
            bool selected=strcmp(item->id,outputs->selected)==0;
            ImGui::PushID((int)i);
            if (ImGui::Selectable(item->name,selected) && outputs->switch_supported && (stats->granted_caps & MD_CAP_MONITOR)) {
                snprintf(o->output,sizeof(o->output),"%s",item->id); o->output_changed=true;
            }
            ImGui::PopID();
        }
    }
    if (stats->connected && stats->quality_supported) {
        if (ImGui::CollapsingHeader("Session quality")) {
            ImGui::Text("Applied: cap %ux%u, %.2f Mbps, %u fps",
                stats->quality.max_width, stats->quality.max_height,
                stats->quality.bitrate / 1000000.0f, stats->quality.fps);
            ImGui::InputInt("Max width (0=host)", &o->quality_width);
            ImGui::InputInt("Max height (0=host)", &o->quality_height);
            ImGui::InputInt("Bitrate bps (0=host)", &o->quality_bitrate, 100000);
            ImGui::InputInt("FPS (0=host)", &o->quality_fps);
            MdQuality q = {(uint32_t)o->quality_width, (uint32_t)o->quality_height,
                           (uint32_t)o->quality_bitrate, (uint32_t)o->quality_fps};
            if (md_quality_valid(&q) && ImGui::Button("Apply quality")) {
                o->quality = q; o->quality_changed = true;
            }
        }
    }
    render_quick_connect(o, stats);
    ImGui::TextWrapped("Phase: %s", md_client_phase_label(stats->phase));
    if (stats->error != MD_CLIENT_ERROR_NONE)
        ImGui::TextWrapped("Error: %s", md_client_error_label(stats->error));
    if (stats->connected) {
        ImGui::Text("Granted capabilities:");
        ImGui::Text("Video: %s  Agent: %s  Input: %s",
                    stats->granted_caps & MD_CAP_VIDEO ? "yes" : "no",
                    stats->granted_caps & MD_CAP_AGENT ? "yes" : "no",
                    stats->granted_caps & MD_CAP_INPUT ? "yes" : "no");
    }
    if (stats->audio_available) {
        if (ImGui::Button(stats->audio_playing ? "Mute host audio" : "Unmute host audio"))
            o->action = MD_OVERLAY_AUDIO;
        if (stats->audio_playing && stats->audio_volume)
            ImGui::SliderFloat("Audio volume", stats->audio_volume, 0.f, 1.f, "%.2f");
        if (stats->audio_status) ImGui::TextUnformatted(stats->audio_status);
    }
#ifdef MD_HAVE_VIEWER_TERMINAL
    if (stats->terminal) {
        if (stats->terminal->op) {
            if (ImGui::Button("Stop terminal")) o->action = MD_OVERLAY_TERMINAL_STOP;
        } else if (stats->terminal_available && ImGui::Button("Open terminal…")) {
            ImGui::OpenPopup("Open host terminal?");
        }
        if (ImGui::BeginPopupModal("Open host terminal?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            if (!stats->terminal_available) ImGui::CloseCurrentPopup();
            else {
                ImGui::TextUnformatted("This shell grants command execution as the host desktop user.");
                if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
                ImGui::SameLine();
                if (ImGui::Button("Open terminal")) {
                    o->action = MD_OVERLAY_TERMINAL_OPEN;
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::EndPopup();
        }
    }
#endif
    /* A newly prepared upload names the destination unless one is typed. */
    if (stats->file_source && std::strcmp(stats->file_source, o->file_source)) {
        std::snprintf(o->file_source, sizeof(o->file_source), "%s", stats->file_source);
        md_overlay_file_prefill(o, nullptr, stats->file_source);
    } else if (!stats->file_source) {
        o->file_source[0] = 0;
    }
    bool file_target = o->file_root[0] && o->file_path[0];
    bool file_idle = stats->connected && !stats->file_busy;
    MdOverlayAction shortcut = o->shortcut;
    o->shortcut = MD_OVERLAY_NONE;
    if (shortcut == MD_OVERLAY_FILE_CHOOSE && file_idle && stats->file_write)
        o->action = MD_OVERLAY_FILE_CHOOSE;
    else if (shortcut == MD_OVERLAY_FILE_RECEIVE && file_idle && stats->file_read && file_target)
        o->action = MD_OVERLAY_FILE_RECEIVE;
    if (stats->connected && (stats->file_read || stats->file_write || stats->file_busy || stats->file_status)) {
        if (stats->file_status) ImGui::TextWrapped("%s", stats->file_status);
        if (stats->file_busy) {
            ImGui::ProgressBar(stats->file_size ? (float)stats->file_done / stats->file_size : 0.0f);
            if (ImGui::Button("Cancel file transfer")) o->action = MD_OVERLAY_FILE_CANCEL;
        } else if (ImGui::CollapsingHeader("Files", ImGuiTreeNodeFlags_DefaultOpen)) {
            ImGui::InputText("Root ID", o->file_root, sizeof(o->file_root));
            ImGui::InputText("Relative path", o->file_path, sizeof(o->file_path));
            if (stats->file_chooser_unavailable) {
                render_typed_paths(o, stats, file_target);
                ImGui::Separator();
            }
            if (stats->file_read) {
                ImGui::BeginDisabled(!file_target);
                if (ImGui::Button("Receive file…")) o->action = MD_OVERLAY_FILE_RECEIVE;
                ImGui::EndDisabled();
                ImGui::SameLine();
                ImGui::TextDisabled(MD_FILE_SHORTCUT_PREFIX "S");
            }
            if (stats->file_write) {
                if (ImGui::Button("Send file…")) o->action = MD_OVERLAY_FILE_CHOOSE;
                ImGui::SameLine();
                ImGui::TextDisabled(MD_FILE_SHORTCUT_PREFIX "O");
                if (stats->file_source) {
                    ImGui::TextWrapped("%s (%llu bytes)", stats->file_source,
                                       (unsigned long long)stats->file_size);
                    ImGui::BeginDisabled(!file_target);
                    if (ImGui::Button("Send")) o->action = MD_OVERLAY_FILE_SEND;
                    ImGui::EndDisabled();
                } else ImGui::TextUnformatted("Or drop a local file on the window.");
            }
            if (!stats->file_chooser_unavailable) {
                ImGui::Separator();
                render_typed_paths(o, stats, file_target);
            }
        }
    }
    if (stats->connected && stats->screenshot_available && ImGui::Button("Capture screenshot"))
        o->action = MD_OVERLAY_SCREENSHOT;
    if (stats->connected && stats->screenshot_png) {
        ImGui::Text("Screenshot staged in memory (%zu bytes)", stats->screenshot_length);
        if (ImGui::Button("Save screenshot…")) o->action = MD_OVERLAY_SAVE_SCREENSHOT;
    }
    if (stats->connected && stats->screenshot_status)
        ImGui::TextUnformatted(stats->screenshot_status);
    if (stats->status_message && stats->status_message[0]) {
        ImGui::TextWrapped("%s", stats->status_message);
    }

    if (stats->encoder_name) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.8f, 1.0f),
                           "(%s)", stats->encoder_name);
    }

    ImGui::Separator();

    /* ── Latency breakdown ───────────────────────────────── */
    ImGui::Text("Latency");
    ImGui::Indent(10.0f);

    /* Color-code total latency */
    ImVec4 lat_color;
    if (o->smooth_latency < 16.0f)
        lat_color = ImVec4(0.2f, 0.9f, 0.2f, 1.0f);    /* green: <16ms */
    else if (o->smooth_latency < 33.0f)
        lat_color = ImVec4(0.9f, 0.9f, 0.2f, 1.0f);    /* yellow: <33ms */
    else
        lat_color = ImVec4(0.9f, 0.2f, 0.2f, 1.0f);    /* red: >33ms */

    ImGui::TextColored(lat_color, "Total:  %5.1f ms", o->smooth_latency);
    ImGui::Text("Encode: %5.1f ms", o->smooth_encode);
    ImGui::Text("Decode: %5.1f ms", o->smooth_decode);
    ImGui::Text("RTT:    %5.1f ms", o->smooth_rtt);

    ImGui::Unindent(10.0f);

    /* ── FPS & Bitrate ───────────────────────────────────── */
    ImGui::Separator();
    ImGui::Text("FPS: %.0f", o->smooth_fps);
    ImGui::SameLine(140);
    ImGui::Text("%.1f Mbps", o->smooth_bitrate);

    /* ── Disconnect button ───────────────────────────────── */
    ImGui::Separator();
    ImGui::Spacing();

    ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.6f, 0.1f, 0.1f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered,  ImVec4(0.8f, 0.2f, 0.2f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,   ImVec4(0.5f, 0.05f, 0.05f, 1.0f));

    if (stats->paused) {
        if (ImGui::Button("Connect / Retry")) o->action = MD_OVERLAY_RETRY;
    } else {
        if (ImGui::Button(stats->connected ? "Disconnect" : "Cancel connection"))
            o->action = MD_OVERLAY_DISCONNECT;
    }
    ImGui::SameLine();
    if (ImGui::Button("Quit")) o->action = MD_OVERLAY_QUIT;

    ImGui::PopStyleColor(3);

    /* ── Footer hint ─────────────────────────────────────── */
    ImGui::Spacing();
    ImGui::TextColored(ImVec4(0.4f, 0.4f, 0.5f, 0.7f),
                       "F1: toggle overlay | Escape: controls");

    ImGui::End();

#ifdef MD_HAVE_VIEWER_TERMINAL
    if (stats->terminal) md_terminal_draw(stats->terminal);
#endif
    render_draw_data(o);
}

bool md_overlay_wants_mouse(MdOverlay *o) {
    if (!o) return false;
    return ImGui::GetIO().WantCaptureMouse;
}

bool md_overlay_wants_keyboard(MdOverlay *o) {
    if (!o) return false;
    return ImGui::GetIO().WantCaptureKeyboard;
}

void md_overlay_destroy(MdOverlay *o) {
    if (!o) return;

    ImGui_ImplSDLRenderer2_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();

    std::free(o);
}

} /* extern "C" */

bool md_overlay_take_quality(MdOverlay *o, MdQuality *quality) {
    if (!o || !quality || !o->quality_changed) return false;
    *quality = o->quality; o->quality_changed = false; return true;
}

bool md_overlay_take_output(MdOverlay *o,char output[32]) {
    if (!o || !output || !o->output_changed) return false;
    snprintf(output,32,"%s",o->output); o->output_changed=false; return true;
}
