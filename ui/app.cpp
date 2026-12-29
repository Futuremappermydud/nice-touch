#include "../app/common.h"
#include "../app/update.h"

#include <gtk/gtk.h>
#include <deque>
#include <sys/wait.h>

namespace {
using namespace nt;
constexpr char app_id[] = "dev.nicetouch.Controllers";
constexpr char css[] = R"css(
window.nt { background: #171d25; color: #e6eaee;
    font-family: "Motiva Sans", "Adwaita Sans", "Noto Sans", sans-serif; font-size: 18px; }
.nt-dim { color: #9aa4b0; }

/* status line */
.nt-status-icon { min-width: 48px; min-height: 48px; border-radius: 24px; }
.nt-status { font-size: 30px; font-weight: 700; color: #fff; }
.nt-spinner { color: #10161d; }
.nt-frame-c { background: #59bf40; } .nt-quest-c { background: #1a9fff; }
.nt-wait-c { background: #e8b23a; } .nt-off-c { background: #4a5563; }

.nt-problem { padding: 14px 18px; border-radius: 8px; background: rgba(232,178,58,.14);
    border: 1px solid rgba(232,178,58,.35); }
.nt-problem-title { font-weight: 700; color: #f3c766; }
.nt-problem-text { color: #e6d3a8; }

/* update, at the right of the status line */
.nt-update-title { font-weight: 700; color: #fff; }
.nt-update-text { color: #9aa4b0; }
.nt-update-spinner { color: #9aa4b0; }

/* pair cards */
.nt-card { border-radius: 10px; background: #1f2731; padding: 18px 22px 20px; border: 1px solid #2a3440; }
.nt-card.nt-active.nt-frame { background: #1f2d27; border-color: #59bf40; }
.nt-card.nt-active.nt-quest { background: #1c2a3a; border-color: #1a9fff; }
.nt-card-name { font-size: 22px; font-weight: 700; color: #fff; }
.nt-tag { font-size: 18px; font-weight: 700; padding: 4px 12px; border-radius: 14px; color: #9aa4b0;
    background: #2a3440; }
.nt-tag.nt-live { color: #10161d; }
.nt-tag.nt-live.nt-frame-c { background: #59bf40; } .nt-tag.nt-live.nt-quest-c { background: #1a9fff; }
.nt-tag.nt-live.nt-wait-c { background: #e8b23a; }

.nt-row { padding: 18px 0; font-size: 22px; }
.nt-row.nt-has-btn { padding: 4px 0; }
.nt-row.nt-sep { border-top: 1px solid rgba(255,255,255,.07); }
.nt-side { font-weight: 600; color: #e6eaee; }
.nt-side.nt-down { color: #9aa4b0; }
.nt-state { color: #9aa4b0; }
.nt-dot { min-width: 12px; min-height: 12px; border-radius: 6px; }
@keyframes nt-pulse { 0% { opacity: 1; } 50% { opacity: .25; } 100% { opacity: 1; } }
.nt-pulse { animation: nt-pulse 1.2s ease-in-out infinite; }
.nt-pct { font-weight: 600; color: #e6eaee; font-feature-settings: "tnum"; }
levelbar.nt-batt { min-width: 44px; }
levelbar.nt-batt trough { min-height: 18px; padding: 2px; border-radius: 4px; border: 2px solid #9aa4b0;
    background: none; box-shadow: none; }
levelbar.nt-batt block.filled { border-radius: 1px; background: #59bf40; border: none; }
levelbar.nt-batt block.empty { background: none; border: none; }
levelbar.nt-batt.nt-mid block.filled { background: #e8b23a; }
levelbar.nt-batt.nt-low block.filled { background: #e5534b; }
levelbar.nt-batt.nt-low trough { border-color: #e5534b; }

.nt-how { color: #9aa4b0; }
.nt-btn { min-height: 56px; padding: 0 20px; border-radius: 8px; font-size: 18px; font-weight: 600;
    color: #fff; background: #2f3a47; border: none; box-shadow: none; }
.nt-btn:hover { background: #46566a; }
button:focus-visible { outline: 3px solid #8fd0ff; outline-offset: 2px; }

/* mode */
.nt-section { font-size: 18px; font-weight: 600; color: #9aa4b0; }
.nt-seg { background: #10161d; border-radius: 10px; padding: 4px; }
.nt-seg button { min-height: 56px; background: none; border: none; box-shadow: none; color: #c3cad2;
    font-size: 18px; font-weight: 600; padding: 0 18px; border-radius: 7px; }
.nt-seg button:hover { background: rgba(255,255,255,.16); color: #fff; }
.nt-seg button.nt-on { background: #1a9fff; color: #10161d; }
)css";

constexpr const char* colors[] = {"nt-frame-c", "nt-quest-c", "nt-wait-c", "nt-off-c"};
constexpr const char* pair_path =
    "M7 2a4 4 0 0 0-4 4c0 1.6.9 3 2.3 3.6L6.9 21a1.5 1.5 0 0 0 3 0l.7-11.4A4 4 0 0 0 7 2zm0 "
    "2.3a1.7 1.7 0 1 1 0 3.4 1.7 1.7 0 0 1 0-3.4zM17 2a4 4 0 0 1 4 4c0 1.6-.9 3-2.3 3.6L17.1 "
    "21a1.5 1.5 0 0 1-3 0l-.7-11.4A4 4 0 0 1 17 2zm0 2.3a1.7 1.7 0 1 0 0 3.4 1.7 1.7 0 0 0 0-3.4z";
constexpr const char* bolt_path = "M13 2 4 14h6l-1 8 9-12h-6z";

GtkWidget* box(int spacing = 0, GtkOrientation axis = GTK_ORIENTATION_HORIZONTAL) {
    return gtk_box_new(axis, spacing);
}
void add(GtkWidget* parent, GtkWidget* child) { gtk_box_append(GTK_BOX(parent), child); }
void toggle(GtkWidget* widget, const char* style, bool on) {
    if (on == bool(gtk_widget_has_css_class(widget, style))) return;
    if (on) gtk_widget_add_css_class(widget, style);
    else gtk_widget_remove_css_class(widget, style);
}
void color(GtkWidget* widget, std::string_view selected) {
    for (const auto* style : colors) toggle(widget, style, selected == style);
}
GtkWidget* label(const char* text, const char* style, bool wrap = false, float align = 0) {
    auto* widget = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(widget), align);
    gtk_widget_add_css_class(widget, style);
    if (wrap) {
        gtk_label_set_wrap(GTK_LABEL(widget), TRUE);
        gtk_label_set_natural_wrap_mode(GTK_LABEL(widget), GTK_NATURAL_WRAP_WORD);
    }
    return widget;
}
void set_text(GtkWidget* label, const std::string& text) {
    if (text != gtk_label_get_text(GTK_LABEL(label))) gtk_label_set_text(GTK_LABEL(label), text.c_str());
}
GtkWidget* icon(const char* path, const char* fill, int size) {
    const auto pixels = std::to_string(size * 2);
    const auto svg = "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 24 24\" width=\"" + pixels
        + "\" height=\"" + pixels + "\"><path fill=\"" + fill + "\" d=\"" + path + "\"/></svg>";
    auto* loader = gdk_pixbuf_loader_new_with_type("svg", nullptr);
    GtkWidget* image = nullptr;
    if (loader) {
        const bool written = gdk_pixbuf_loader_write(loader, reinterpret_cast<const guchar*>(svg.data()), svg.size(), nullptr);
        const bool closed = gdk_pixbuf_loader_close(loader, nullptr);
        if (written && closed) {
            auto* pixbuf = gdk_pixbuf_loader_get_pixbuf(loader);
            auto* pixels = gdk_pixbuf_read_pixel_bytes(pixbuf);
            const auto format = gdk_pixbuf_get_has_alpha(pixbuf) ? GDK_MEMORY_R8G8B8A8 : GDK_MEMORY_R8G8B8;
            auto* texture = gdk_memory_texture_new(gdk_pixbuf_get_width(pixbuf), gdk_pixbuf_get_height(pixbuf),
                                                   format, pixels, gdk_pixbuf_get_rowstride(pixbuf));
            image = gtk_image_new_from_paintable(GDK_PAINTABLE(texture));
            g_object_unref(texture);
            g_bytes_unref(pixels);
        }
        g_object_unref(loader);
    }
    if (!image) image = gtk_image_new();
    gtk_image_set_pixel_size(GTK_IMAGE(image), size);
    return image;
}
bool pairing_active(const Json& pairing) {
    const auto state = pairing.value("state", "off");
    return state == "searching" || state == "pairing";
}
bool pairing_stylus(const Json& pairing) { return pairing.value("device", "touch") == "stylus"; }
// Names the buttons to hold on the stylus, or on each Touch Plus that still needs pairing.
std::string pairing_advice(const Json& pairing, const Json& touch) {
    const bool pen = pairing_stylus(pairing);
    if (!pairing.value("side", Json()).is_null())
        return pen ? "Keep the MX Ink close until it’s paired." : "Keep the controller close until it’s paired.";
    const auto done = pairing.value("paired", Json::array());
    bool left = false, right = false;
    for (const auto& item : touch) {
        const auto hand = item.value("side", "");
        if (truth(item, "paired") || std::find(done.begin(), done.end(), hand) != done.end()) continue;
        (hand == "left" ? left : right) = true;
    }
    std::string text = pen ? "Hold the MX Ink’s back button and Meta button for 4 seconds, until its light blinks."
        : left && !right ? "Hold Menu and Y on the left Touch Plus until its light blinks."
        : right && !left ? "Hold Meta and B on the right Touch Plus until its light blinks."
        : "Hold Menu and Y (left) or Meta and B (right) until the light blinks.";
    if (const auto left_s = optional<int>(pairing, "seconds_left")) text += " Stops in " + std::to_string(*left_s) + " s.";
    return text;
}

struct Output {
    int status = -1;
    std::string out, err;
};
// Runs a program to completion; called from worker threads only.
Output run(const std::vector<std::string>& args) {
    std::vector<char*> argv;
    for (const auto& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);
    char* out = nullptr;
    char* err = nullptr;
    int wait = 0;
    GError* error = nullptr;
    if (!g_spawn_sync(nullptr, argv.data(), nullptr, G_SPAWN_SEARCH_PATH, nullptr, nullptr, &out, &err, &wait, &error)) {
        std::string message = error->message;
        g_error_free(error);
        throw std::runtime_error(message);
    }
    Output result{WIFEXITED(wait) ? WEXITSTATUS(wait) : -1, out ? out : "", err ? err : ""};
    g_free(out);
    g_free(err);
    return result;
}
std::string last_line(std::string text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.pop_back();
    const auto start = text.rfind('\n');
    return start == std::string::npos ? text : text.substr(start + 1);
}

// After an update the running service and SteamVR's copy of the driver still map the replaced files.
bool restart_pending(const fs::path& root) {
    std::error_code error;
    const auto prefix = root.string() + "/";
    for (const auto& entry : fs::directory_iterator("/proc", error)) {
        const auto pid = entry.path().filename().string();
        if (pid.find_first_not_of("0123456789") != std::string::npos) continue;
        std::string name;
        std::getline(std::ifstream(entry.path() / "comm"), name);
        if (name != "nice-touch-serv" && name != "vrserver") continue;
        std::ifstream maps(entry.path() / "maps");
        for (std::string line; std::getline(maps, line);) {
            constexpr std::string_view deleted = " (deleted)";
            if (line.find(prefix) != std::string::npos && line.size() > deleted.size()
                && line.compare(line.size() - deleted.size(), deleted.size(), deleted) == 0) return true;
        }
    }
    return false;
}

Json check_release(const fs::path& root, const std::string& installed) {
    Json result{{"restart", restart_pending(root)}};
    const auto reply = run({"curl", "--fail", "--silent", "--show-error", "--location", "--max-time", "20",
                            "--header", "Accept: application/vnd.github+json", "--user-agent", "nice-touch-updater",
                            std::string("https://api.github.com/repos/") + release_repo + "/releases/latest"});
    if (reply.status != 0) {
        result["error"] = "update check failed: " + last_line(reply.err);
        return result;
    }
    const auto release = Json::parse(reply.out);
    const auto tag = release.value("tag_name", "");
    const auto assets = release.value("assets", Json::array());
    const bool packaged = std::any_of(assets.begin(), assets.end(), [](const Json& asset) {
        return asset.value("name", "") == release_asset && asset.value("state", "uploaded") == "uploaded";
    });
    if (!release.value("draft", false) && !release.value("prerelease", false) && packaged && safe_tag(tag)
        && newer_version(tag, installed)) result["latest"] = tag;
    return result;
}

Json install_release(const fs::path& root, const std::string& tag) {
    // The installer replaces the folder it lives in, so run a copy held in memory.
    const auto script = contents(root / "install.sh");
    const auto reply = run({"bash", "-c", script, "nice-touch-install", tag});
    if (reply.status != 0) throw std::runtime_error(last_line(reply.err + reply.out));
    return Json::object();
}

struct Row {
    GtkWidget* widget = box(14);
    GtkWidget* side = label("", "nt-side");
    GtkWidget* dot = box();
    GtkWidget* state = label("", "nt-state");
    GtkWidget* bolt = icon(bolt_path, "#f3c766", 20);
    GtkWidget* percent = label("", "nt-pct", false, 1);
    GtkWidget* bar = gtk_level_bar_new_for_interval(0, 1);
    GtkWidget* battery = box(8);
    GtkWidget* pair = gtk_button_new_with_label("Pair");

    explicit Row(bool first) {
        gtk_widget_add_css_class(widget, "nt-row");
        toggle(widget, "nt-sep", !first);
        gtk_widget_set_size_request(side, 80, -1);
        gtk_widget_set_valign(dot, GTK_ALIGN_CENTER);
        gtk_widget_add_css_class(dot, "nt-dot");
        gtk_label_set_ellipsize(GTK_LABEL(state), PANGO_ELLIPSIZE_END);
        auto* connection = box(10);
        gtk_widget_set_hexpand(connection, TRUE);
        add(connection, dot);
        add(connection, state);
        gtk_widget_set_size_request(percent, 64, -1);
        gtk_widget_set_valign(bar, GTK_ALIGN_CENTER);
        gtk_widget_add_css_class(bar, "nt-batt");
        gtk_level_bar_set_mode(GTK_LEVEL_BAR(bar), GTK_LEVEL_BAR_MODE_CONTINUOUS);
        for (const auto* name : {"low", "high", "full"}) gtk_level_bar_remove_offset_value(GTK_LEVEL_BAR(bar), name);
        for (auto* item : {bolt, percent, bar}) add(battery, item);
        gtk_widget_add_css_class(pair, "nt-btn");
        gtk_widget_set_valign(pair, GTK_ALIGN_CENTER);
        gtk_widget_set_visible(pair, FALSE);
        for (auto* item : {side, connection, battery, pair}) add(widget, item);
    }
    void update(const Json& entry, const char* text, const char* style, bool up = false, bool pulse = false,
                std::optional<double> fraction = {}, bool charging = false, bool pairable = false) {
        const auto hand = optional<std::string>(entry, "side").value_or("");
        gtk_widget_set_visible(pair, pairable);
        toggle(widget, "nt-has-btn", pairable);
        toggle(side, "nt-down", !up);
        set_text(side, hand == "left" ? "Left" : hand == "right" ? "Right" : hand == "stylus" ? "MX Ink" : "—");
        toggle(dot, "nt-pulse", pulse);
        color(dot, style);
        set_text(state, text);
        gtk_widget_set_visible(battery, fraction.has_value());
        if (fraction) {
            const int pct = std::nearbyint(std::clamp(*fraction, 0.0, 1.0) * 100);
            set_text(percent, std::to_string(pct) + "%");
            gtk_level_bar_set_value(GTK_LEVEL_BAR(bar), pct / 100.0);
            toggle(bar, "nt-low", pct <= 15);
            toggle(bar, "nt-mid", pct > 15 && pct <= 30);
            gtk_widget_set_visible(bolt, charging);
        }
    }
};

class Card {
    const bool quest;
    std::function<void(Json)> send;
    Row rows[3]{Row(true), Row(false), Row(false)};  // the third is the MX Ink, on the Quest card
    GtkWidget* tag = label("", "nt-tag");
    GtkWidget* hint = label("", "nt-how", true);
    GtkWidget* button = gtk_button_new();
    std::string action;
public:
    GtkWidget* widget = box(0, GTK_ORIENTATION_VERTICAL);

    Card(bool quest, std::function<void(Json)> send) : quest(quest), send(std::move(send)) {
        gtk_widget_set_hexpand(widget, TRUE);
        gtk_widget_set_valign(widget, GTK_ALIGN_START);
        gtk_widget_add_css_class(widget, "nt-card");
        gtk_widget_add_css_class(widget, quest ? "nt-quest" : "nt-frame");
        auto* head = box(12);
        gtk_widget_set_margin_bottom(head, 6);
        add(head, label(quest ? "Quest Touch Plus" : "Steam Frame", "nt-card-name"));
        gtk_widget_set_hexpand(tag, TRUE);
        gtk_widget_set_halign(tag, GTK_ALIGN_END);
        gtk_widget_set_valign(tag, GTK_ALIGN_CENTER);
        add(head, tag);
        add(widget, head);
        for (auto& row : rows) add(widget, row.widget);
        gtk_widget_set_margin_top(hint, 10);
        add(widget, hint);
        gtk_widget_set_margin_top(button, 14);
        gtk_widget_add_css_class(button, "nt-btn");
        add(widget, button);
        g_signal_connect(button, "clicked", G_CALLBACK(+[](GtkButton*, gpointer data) {
            auto& card = *static_cast<Card*>(data);
            if (card.action == "cancel-pairing") card.send({{"cmd", "pairing"}, {"action", "cancel"}});
            else if (!card.action.empty()) card.send({{"cmd", "use"}, {"pair", card.action}});
        }), this);
        for (auto& row : rows)
            g_signal_connect(row.pair, "clicked", G_CALLBACK(+[](GtkButton* button, gpointer data) {
                auto& card = *static_cast<Card*>(data);
                const bool pen = GTK_WIDGET(button) == card.rows[2].pair;
                card.send({{"cmd", "pairing"}, {"action", "start"}, {"device", pen ? "stylus" : "touch"}});
            }), this);
    }
    void update(const Json& status) {
        const std::string mode = status.at("mode");
        const bool handover = truth(status, "handover");
        const bool active = quest ? status["owner"] == "quest" : status["owner"] == "frame" && !handover;
        const bool starting = quest && active && status["radio"] != "quest";
        const char* palette = quest ? "nt-quest-c" : "nt-frame-c";
        const auto pairing = status.value("pairing", Json::object());
        const bool pairing_now = pairing_active(pairing);
        const auto touch = status.value("quest", Json::array());
        const auto stylus = status.value("stylus", Json());
        const bool has_stylus = stylus.is_object() && truth(stylus, "paired");
        const bool stylus_live = has_stylus && truth(stylus, "connected");
        const bool any_touch_paired =
            std::any_of(touch.begin(), touch.end(), [](const Json& item) { return truth(item, "paired"); });
        const bool any_paired = has_stylus || any_touch_paired;
        const char* tag_text = "Standby";
        const char* tag_color = "";
        std::string advice;
        const char* button_text = "Switch now";
        action.clear();
        if (pairing_now) {
            if (quest) {
                tag_text = "Pairing";
                tag_color = "nt-wait-c";
                action = "cancel-pairing";
                button_text = "Cancel";
                advice = pairing_advice(pairing, touch);
            } else {
                tag_text = "Paused";
                advice = "Back on when pairing ends.";
            }
        } else if (quest && !any_paired) {
            if (mode == "quest") advice = "Pair a Touch Plus to use it.";
        } else if (handover) {
            tag_text = quest ? "Starting" : "Turning off";
            tag_color = "nt-wait-c";
            if (quest && mode == "auto") {
                action = "frame";
                button_text = "Cancel";
            }
        } else if (active) {
            tag_text = starting ? "Starting" : "Active";
            tag_color = starting ? "nt-wait-c" : palette;
            const bool waiting = std::any_of(touch.begin(), touch.end(), [&](const Json& item) {
                return truth(item, "paired") && !truth(item, "connected") && !(stylus_live && item.value("side", "") == "right");
            });
            if (quest && pairing.value("state", "") == "done") {
                if (pairing_stylus(pairing)) {
                    if (has_stylus && !stylus_live) advice = "Press a button on the MX Ink to connect it.";
                } else if (waiting) advice = "Waiting for newly paired controllers to connect.";
            }
        } else if (mode == "auto") {
            action = quest ? "quest" : "frame";
            if (quest && status.value("watching_quest", "") == "listening")
                advice = any_touch_paired ? "Press a Touch Plus button to switch." : "Press a button on the MX Ink to switch.";
            if (quest && status.value("watching_quest", "") == "paused")
                advice = std::string("Keep the Frames still, then press ") + (any_touch_paired ? "a Touch Plus button." : "a button on the MX Ink.");
            if (!quest && truth(status, "watching_frame")) advice = "Press the Menu button on a Frame controller to switch.";
        } else {
            advice = quest ? "Off while Steam Frame only is selected." : "Off while Touch Plus only is selected.";
        }
        toggle(widget, "nt-active", active && !pairing_now);
        set_text(tag, tag_text);
        toggle(tag, "nt-live", *tag_color != '\0');
        color(tag, tag_color);
        set_text(hint, advice);
        gtk_widget_set_visible(hint, !advice.empty());
        if (!action.empty() && g_strcmp0(gtk_button_get_label(GTK_BUTTON(button)), button_text))
            gtk_button_set_label(GTK_BUTTON(button), button_text);
        gtk_widget_set_visible(button, !action.empty());

        auto controllers = status.value(quest ? "quest" : "frame", Json::array());
        if (quest && stylus.is_object()) controllers.push_back(stylus);
        if (!quest && controllers.empty())
            controllers = Json::array({{{"side", "left"}, {"unknown", true}}, {{"side", "right"}, {"unknown", true}}});
        for (size_t i = 0; i < std::size(rows); ++i) {
            auto& row = rows[i];
            gtk_widget_set_visible(row.widget, i < controllers.size());
            if (i >= controllers.size()) continue;
            const auto& item = controllers[i];
            const auto hand = item.value("side", "");
            const bool pen = hand == "stylus";
            const auto just_paired = pairing.value("paired", Json::array());
            if (quest && pairing_now) {
                if (pairing.value("side", Json()) == hand) row.update(item, "Pairing…", "nt-wait-c", true, true);
                else if (truth(item, "paired") || std::find(just_paired.begin(), just_paired.end(), hand) != just_paired.end())
                    row.update(item, "Paired", palette, true);
                else if (pen != pairing_stylus(pairing)) row.update(item, "Not paired", "nt-off-c");
                else row.update(item, "Searching…", "nt-wait-c", false, true);
            } else if (quest && !truth(item, "paired")) row.update(item, "Not paired", "nt-off-c", false, false, {}, false, true);
            else if (truth(item, "unknown")) row.update(item, "Not found yet", "nt-off-c");
            else if (truth(item, "connected")) {
                auto charge = optional<double>(item, "battery");
                if (quest && charge) *charge /= 100;
                std::string text = "Connected";
                // Major and minor are enough here; nice-touch-ctl and the log have the patch number.
                if (const auto firmware = optional<std::string>(item, "firmware"))
                    text += " · v" + firmware->substr(0, firmware->rfind('.'));
                row.update(item, text.c_str(), palette, true, false, charge, truth(item, "charging"));
            } else if (hand == "right" && quest && active && stylus_live) {
                row.update(item, "MX Ink in use", "nt-off-c");  // the stylus takes the right hand's place
            } else if (pen && !starting && any_touch_paired) {
                row.update(item, "Asleep", "nt-off-c");  // the Touch Plus works without it: nothing to wait for
            } else if (quest && active) {
                row.update(item, starting ? "Starting…" : "Press a button to connect", "nt-wait-c", false, true);
            } else if (!quest && truth(item, "advertising")) {
                row.update(item, "Waking up", palette, true, true);
            } else row.update(item, quest ? "Asleep" : "Asleep · press Menu to wake", "nt-off-c");
        }
    }
};

class Window {
    GtkWidget* window;
    GtkWidget* status_icon = box();
    GtkWidget* glyph = icon(pair_path, "#10161d", 28);
    GtkWidget* spinner = gtk_spinner_new();
    GtkWidget* title = label("", "nt-status");
    GtkWidget* details = box(24, GTK_ORIENTATION_VERTICAL);
    GtkWidget* problems = box(10, GTK_ORIENTATION_VERTICAL);
    std::vector<std::pair<std::string, std::string>> problem_list;
    std::map<std::string, GtkWidget*> mode_buttons;
    std::deque<Json> commands;
    bool busy = false, closed = false;
    guint timer = 0;
    Card frame{false, [this](Json data) { command(std::move(data)); }};
    Card quest{true, [this](Json data) { command(std::move(data)); }};

    enum class Update { none, available, installing, failed, restart, restarting };
    Update update = Update::none;
    fs::path install_root;
    std::string installed_version, latest_version;
    bool checking = false;
    guint check_timer = 0, recheck_timer = 0;
    GtkWidget* update_panel = box(16);
    GtkWidget* update_title = label("", "nt-update-title", false, 1);
    GtkWidget* update_text = label("", "nt-update-text", false, 1);
    GtkWidget* update_spinner = gtk_spinner_new();
    GtkWidget* update_button = gtk_button_new();

    // Runs work on a worker thread and hands its result (or {"error": …}) to done on the main thread.
    void background(std::function<Json()> work, std::function<void(const Json&)> done) {
        struct Job { std::function<Json()> work; std::function<void(const Json&)> done; Json result; };
        auto* task = g_task_new(window, nullptr, +[](GObject* source, GAsyncResult* result, gpointer) {
            auto& self = *static_cast<Window*>(g_object_get_data(source, "nice-touch-window"));
            auto& job = *static_cast<Job*>(g_task_get_task_data(G_TASK(result)));
            if (!self.closed) job.done(job.result);
        }, nullptr);
        g_task_set_task_data(task, new Job{std::move(work), std::move(done), {}},
                             +[](gpointer data) { delete static_cast<Job*>(data); });
        g_task_run_in_thread(task, +[](GTask* task, gpointer, gpointer data, GCancellable*) {
            auto& job = *static_cast<Job*>(data);
            try {
                job.result = job.work();
            } catch (const std::exception& error) {
                job.result = {{"error", error.what()}};
            }
            g_task_return_boolean(task, TRUE);
        });
        g_object_unref(task);
    }
    // Only a release install in its standard place can update itself; checkouts and dev builds never check.
    void find_installed_version() {
        try {
            const auto root = checkout();
            if (root != home() / ".local/share/nice-touch" || !fs::exists(root / ".nice-touch-release")
                || !fs::exists(root / "install.sh")) return;
            auto version = contents(root / "VERSION");
            while (!version.empty() && std::isspace(static_cast<unsigned char>(version.back()))) version.pop_back();
            if (!version_parts(version)) return;
            install_root = root;
            installed_version = version;
        } catch (const std::exception&) {}
    }
    void check_for_update() {
        if (install_root.empty() || checking || update == Update::installing || update == Update::restarting) return;
        checking = true;
        background([root = install_root, installed = installed_version] { return check_release(root, installed); },
                   [this](const Json& result) {
            checking = false;
            if (result.contains("error")) std::cerr << "Nice Touch: " << result["error"].get<std::string>() << '\n';
            if (update == Update::installing || update == Update::restarting) return;
            if (truth(result, "restart")) update = Update::restart;
            else if (result.contains("latest")) {
                latest_version = result["latest"];
                if (update != Update::failed) update = Update::available;
            } else if (!result.contains("error") && update != Update::failed) update = Update::none;
            show_update();
        });
    }
    void install_update() {
        update = Update::installing;
        show_update();
        background([root = install_root, tag = latest_version] { return install_release(root, tag); },
                   [this](const Json& result) {
            if (result.contains("error")) {
                std::cerr << "Nice Touch: update failed: " << result["error"].get<std::string>() << '\n';
                update = Update::failed;
            } else {
                installed_version = latest_version;
                update = Update::restart;
            }
            show_update();
        });
    }
    void restart_steamvr() {
        update = Update::restarting;
        show_update();
        background([] {
            const std::vector<std::string> restart{"systemctl", "--user", "restart", "steamvr.service"};
            const auto reply = run(restart);
            if (reply.status != 0) throw std::runtime_error(last_line(reply.err));
            return Json::object();
        }, [this](const Json& result) {
            if (result.contains("error")) {
                std::cerr << "Nice Touch: SteamVR restart failed: " << result["error"].get<std::string>() << '\n';
                update = Update::restart;
            } else update = Update::none;
            show_update();
            // Confirm the new service and driver took over.
            if (!recheck_timer) recheck_timer = g_timeout_add_seconds(20, +[](gpointer data) -> gboolean {
                auto& self = *static_cast<Window*>(data);
                self.recheck_timer = 0;
                self.check_for_update();
                return G_SOURCE_REMOVE;
            }, this);
        });
    }
    void show_update() {
        std::string heading, text, action;
        switch (update) {
        case Update::none: break;
        case Update::available:
            heading = "Nice Touch " + latest_version + " is available";
            text = "You have " + installed_version + ".";
            action = "Update";
            break;
        case Update::installing:
            heading = "Updating to " + latest_version + "…";
            text = "Downloading and installing.";
            break;
        case Update::failed:
            heading = "The update didn’t install.";
            text = "Check the internet connection.";
            action = "Try again";
            break;
        case Update::restart:
            heading = "Update installed";
            text = "Restart to finish.";
            action = "Restart SteamVR";
            break;
        case Update::restarting:
            heading = "Restarting SteamVR…";
            text = "Controllers reconnect when it’s back.";
            break;
        }
        gtk_widget_set_visible(update_panel, update != Update::none);
        if (update == Update::none) return;
        const bool failed = update == Update::failed;
        toggle(update_title, "nt-problem-title", failed);
        toggle(update_title, "nt-update-title", !failed);
        toggle(update_text, "nt-problem-text", failed);
        toggle(update_text, "nt-update-text", !failed);
        set_text(update_title, heading);
        set_text(update_text, text);
        const bool busy = action.empty();
        gtk_widget_set_visible(update_spinner, busy);
        gtk_spinner_set_spinning(GTK_SPINNER(update_spinner), busy);
        gtk_widget_set_visible(update_button, !busy);
        if (!busy && g_strcmp0(gtk_button_get_label(GTK_BUTTON(update_button)), action.c_str()))
            gtk_button_set_label(GTK_BUTTON(update_button), action.c_str());
    }

    void command(Json data) {
        commands.push_back(std::move(data));
        update_async();
    }
    void update_async() {
        if (busy || closed) return;
        const bool action = !commands.empty();
        auto* value = new Json(action ? std::move(commands.front()) : Json{{"cmd", "status"}});
        if (action) commands.pop_front();
        busy = true;
        auto* task = g_task_new(window, nullptr, +[](GObject* source, GAsyncResult* result, gpointer data) {
            auto& self = *static_cast<Window*>(g_object_get_data(source, "nice-touch-window"));
            self.busy = false;
            std::unique_ptr<Json> reply(static_cast<Json*>(g_task_propagate_pointer(G_TASK(result), nullptr)));
            if (self.closed) return;
            if (!data) {
                try {
                    const auto status = reply->value("status", Json::object());
                    self.show(truth(*reply, "ok") && !status.empty() ? status : Json(), truth(*reply, "ok"));
                } catch (const std::exception&) { self.show({}, false); }
            }
            if (data || !self.commands.empty()) self.update_async();
        }, GINT_TO_POINTER(action));
        g_task_set_task_data(task, value, +[](gpointer data) { delete static_cast<Json*>(data); });
        g_task_run_in_thread(task, +[](GTask* task, gpointer, gpointer data, GCancellable*) {
            const auto& command = *static_cast<Json*>(data);
            Json reply = Json::object();
            try {
                reply = request(command);
                if (!truth(reply, "ok") && command["cmd"] != "status")
                    std::cerr << "Nice Touch: " << reply.value("error", "command failed") << '\n';
            } catch (const std::exception& error) {
                if (command["cmd"] != "status") std::cerr << "Nice Touch: " << error.what() << '\n';
            }
            g_task_return_pointer(task, new Json(std::move(reply)), +[](gpointer data) { delete static_cast<Json*>(data); });
        });
        g_object_unref(task);
    }
    void show(const Json& status, bool starting) {
        const bool available = status.is_object() && !status.empty();
        const char* heading = starting ? "Connecting…" : "Nice Touch isn’t running";
        const char* palette = starting ? "nt-wait-c" : "nt-off-c";
        bool spinning = starting;
        std::vector<std::pair<std::string, std::string>> warnings;
        if (available) {
            const bool using_quest = status.at("owner") == "quest";
            const bool handover = truth(status, "handover");
            const auto pairing = status.value("pairing", Json::object());
            const bool pairing_now = pairing_active(pairing);
            spinning = pairing_now || handover || (using_quest && status["radio"] != "quest");
            const auto touch = status.value("quest", Json::array());
            const auto stylus = status.value("stylus", Json());
            const bool only_stylus = stylus.is_object() && truth(stylus, "paired")
                && std::none_of(touch.begin(), touch.end(), [](const Json& item) { return truth(item, "paired"); });
            if (pairing_now) heading = pairing_stylus(pairing) ? "Pairing MX Ink…" : "Pairing Touch Plus…";
            else if (handover) heading = only_stylus ? "Switching to MX Ink…" : "Switching to Touch Plus…";
            else if (spinning) heading = only_stylus ? "Starting MX Ink…" : "Starting Touch Plus…";
            else if (using_quest) heading = only_stylus ? "Using MX Ink" : "Using Quest Touch Plus";
            else heading = "Using Steam Frame controllers";
            palette = spinning ? "nt-wait-c" : using_quest ? "nt-quest-c" : "nt-frame-c";
            if (pairing.value("state", "") == "failed") {
                if (pairing_stylus(pairing))
                    warnings.emplace_back("The MX Ink wasn’t paired.",
                        "Press Pair, then hold its back button and Meta button for 4 seconds, until its light blinks.");
                else
                    warnings.emplace_back("No Touch Plus was paired.",
                        "Hold Menu and Y (left) or Meta and B (right) until the light blinks, then press Pair.");
            }
            if (!truth(status, "driver_report") && status["mode"] == "auto")
                warnings.emplace_back("Automatic switching is paused.", "Restart SteamVR to turn it back on.");
            if (truth(status, "error") && using_quest)
                warnings.emplace_back("The Touch Plus can’t connect right now.",
                    "Nice Touch keeps retrying. Switching to Steam Frame and back can help.");
            for (const auto& [value, button] : mode_buttons) toggle(button, "nt-on", status["mode"] == value);
            frame.update(status);
            quest.update(status);
        } else if (!starting) {
            warnings.emplace_back("The controller service has stopped.", "Restart the Steam Frame to start it again.");
        }
        color(status_icon, palette);
        gtk_widget_set_visible(spinner, spinning);
        gtk_spinner_set_spinning(GTK_SPINNER(spinner), spinning);
        gtk_widget_set_visible(glyph, !spinning);
        set_text(title, heading);
        gtk_widget_set_visible(details, available);
        if (warnings != problem_list) {
            problem_list = std::move(warnings);
            while (auto* child = gtk_widget_get_first_child(problems)) gtk_box_remove(GTK_BOX(problems), child);
            for (const auto& [heading, text] : problem_list) {
                auto* banner = box(2, GTK_ORIENTATION_VERTICAL);
                gtk_widget_add_css_class(banner, "nt-problem");
                add(banner, label(heading.c_str(), "nt-problem-title", true));
                add(banner, label(text.c_str(), "nt-problem-text", true));
                add(problems, banner);
            }
        }
        gtk_widget_set_visible(problems, !problem_list.empty());
    }
public:
    explicit Window(GtkApplication* app) : window(gtk_application_window_new(app)) {
        g_object_set_data_full(G_OBJECT(window), "nice-touch-window", this,
                               +[](gpointer self) { delete static_cast<Window*>(self); });
        g_signal_connect(window, "close-request", G_CALLBACK(+[](GtkWindow*, gpointer data) -> gboolean {
            auto& self = *static_cast<Window*>(data);
            self.closed = true;
            if (self.timer) g_source_remove(std::exchange(self.timer, 0));
            if (self.check_timer) g_source_remove(std::exchange(self.check_timer, 0));
            if (self.recheck_timer) g_source_remove(std::exchange(self.recheck_timer, 0));
            return FALSE;
        }), this);
        gtk_window_set_title(GTK_WINDOW(window), "Nice Touch");
        // Tall enough for three Quest rows, a two-line hint or a problem banner, and the mode row.
        gtk_window_set_default_size(GTK_WINDOW(window), 1000, 690);
        gtk_widget_add_css_class(window, "nt");
        auto* body = box(20, GTK_ORIENTATION_VERTICAL);
        gtk_widget_set_margin_top(body, 28);
        gtk_widget_set_margin_bottom(body, 28);
        gtk_widget_set_margin_start(body, 32);
        gtk_widget_set_margin_end(body, 32);
        auto* status = box(16);
        gtk_widget_set_valign(status_icon, GTK_ALIGN_CENTER);
        gtk_widget_set_halign(status_icon, GTK_ALIGN_START);
        gtk_widget_set_hexpand(status_icon, FALSE);
        gtk_widget_add_css_class(status_icon, "nt-status-icon");
        gtk_widget_set_hexpand(glyph, TRUE);
        gtk_widget_set_hexpand(spinner, TRUE);
        gtk_widget_set_halign(spinner, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(spinner, GTK_ALIGN_CENTER);
        gtk_widget_set_size_request(spinner, 26, 26);
        gtk_widget_add_css_class(spinner, "nt-spinner");
        add(status_icon, glyph);
        add(status_icon, spinner);
        add(status, status_icon);
        gtk_widget_set_valign(title, GTK_ALIGN_CENTER);
        add(status, title);
        // Room for the update button, so the layout doesn't shift when an update appears.
        gtk_widget_set_size_request(status, -1, 56);
        gtk_widget_set_hexpand(update_panel, TRUE);
        gtk_widget_set_halign(update_panel, GTK_ALIGN_END);
        auto* update_words = box(0, GTK_ORIENTATION_VERTICAL);
        gtk_widget_set_valign(update_words, GTK_ALIGN_CENTER);
        for (auto* line : {update_title, update_text}) gtk_label_set_ellipsize(GTK_LABEL(line), PANGO_ELLIPSIZE_END);
        add(update_words, update_title);
        add(update_words, update_text);
        add(update_panel, update_words);
        gtk_widget_set_valign(update_spinner, GTK_ALIGN_CENTER);
        gtk_widget_set_size_request(update_spinner, 26, 26);
        gtk_widget_add_css_class(update_spinner, "nt-update-spinner");
        add(update_panel, update_spinner);
        gtk_widget_set_valign(update_button, GTK_ALIGN_CENTER);
        gtk_widget_add_css_class(update_button, "nt-btn");
        g_signal_connect(update_button, "clicked", G_CALLBACK(+[](GtkButton*, gpointer data) {
            auto& self = *static_cast<Window*>(data);
            if (self.update == Update::available || self.update == Update::failed) self.install_update();
            else if (self.update == Update::restart) self.restart_steamvr();
        }), this);
        add(update_panel, update_button);
        add(status, update_panel);
        add(body, status);
        add(body, problems);
        show_update();
        auto* cards = box(20);
        gtk_box_set_homogeneous(GTK_BOX(cards), TRUE);
        add(cards, frame.widget);
        add(cards, quest.widget);
        add(details, cards);
        auto* spacer = box();
        gtk_widget_set_vexpand(details, TRUE);
        gtk_widget_set_vexpand(spacer, TRUE);
        add(details, spacer);
        auto* mode = box(20);
        add(mode, label("Mode", "nt-section"));
        auto* choices = box(4);
        gtk_widget_set_hexpand(choices, TRUE);
        gtk_box_set_homogeneous(GTK_BOX(choices), TRUE);
        gtk_widget_add_css_class(choices, "nt-seg");
        for (const auto& [name, text] : {std::pair{"auto", "Automatic"}, {"frame", "Steam Frame only"}, {"quest", "Touch Plus only"}}) {
            auto* button = gtk_button_new_with_label(text);
            g_object_set_data(G_OBJECT(button), "mode", const_cast<char*>(name));
            g_signal_connect(button, "clicked", G_CALLBACK(+[](GtkButton* button, gpointer data) {
                const auto* mode = static_cast<const char*>(g_object_get_data(G_OBJECT(button), "mode"));
                static_cast<Window*>(data)->command({{"cmd", "mode"}, {"mode", mode}});
            }), this);
            mode_buttons[name] = button;
            add(choices, button);
        }
        add(mode, choices);
        add(details, mode);
        add(body, details);
        auto* scroller = gtk_scrolled_window_new();
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), body);
        gtk_window_set_child(GTK_WINDOW(window), scroller);
        show({}, true);
        timer = g_timeout_add(500, +[](gpointer data) -> gboolean {
            static_cast<Window*>(data)->update_async();
            return G_SOURCE_CONTINUE;
        }, this);
        update_async();
        find_installed_version();
        check_for_update();
        check_timer = g_timeout_add_seconds(6 * 60 * 60, +[](gpointer data) -> gboolean {
            static_cast<Window*>(data)->check_for_update();
            return G_SOURCE_CONTINUE;
        }, this);
        gtk_window_present(GTK_WINDOW(window));
    }
    ~Window() {
        if (timer) g_source_remove(timer);
        if (check_timer) g_source_remove(check_timer);
        if (recheck_timer) g_source_remove(recheck_timer);
    }
};
}

int main(int argc, char** argv) {
    // systemctl --user needs this to find the user manager when restarting SteamVR after an update.
    if (!std::getenv("XDG_RUNTIME_DIR")) setenv("XDG_RUNTIME_DIR", ("/run/user/" + std::to_string(getuid())).c_str(), 0);
    g_set_prgname(app_id);
    g_set_application_name("Nice Touch");
    auto* app = gtk_application_new(app_id, G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "startup", G_CALLBACK(+[](GApplication*, gpointer) {
        auto* provider = gtk_css_provider_new();
#if GTK_CHECK_VERSION(4, 12, 0)
        gtk_css_provider_load_from_string(provider, css);
#else
        gtk_css_provider_load_from_data(provider, css, -1);
#endif
        gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(provider),
                                                   GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
        g_object_unref(provider);
    }), nullptr);
    g_signal_connect(app, "activate", G_CALLBACK(+[](GtkApplication* application, gpointer) {
        auto* window = gtk_application_get_active_window(application);
        if (window) gtk_window_present(window);
        else new Window(application);
    }), nullptr);
    const int result = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return result;
}
