#include "../app/common.h"

#include <gtk/gtk.h>
#include <deque>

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
// Names the buttons to hold on each Touch Plus that still needs pairing.
std::string pairing_advice(const Json& pairing, const Json& touch) {
    if (!pairing.value("side", Json()).is_null()) return "Keep the controller close until it’s paired.";
    const auto done = pairing.value("paired", Json::array());
    bool left = false, right = false;
    for (const auto& item : touch) {
        const auto hand = item.value("side", "");
        if (truth(item, "paired") || std::find(done.begin(), done.end(), hand) != done.end()) continue;
        (hand == "left" ? left : right) = true;
    }
    std::string text = left && !right ? "Hold Menu and Y on the left Touch Plus until its light blinks."
        : right && !left ? "Hold Meta and B on the right Touch Plus until its light blinks."
        : "Hold Menu and Y (left) or Meta and B (right) until the light blinks.";
    if (const auto left_s = optional<int>(pairing, "seconds_left")) text += " Stops in " + std::to_string(*left_s) + " s.";
    return text;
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
        set_text(side, hand == "left" ? "Left" : hand == "right" ? "Right" : "—");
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
    Row rows[2]{Row(true), Row(false)};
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
            g_signal_connect(row.pair, "clicked", G_CALLBACK(+[](GtkButton*, gpointer data) {
                static_cast<Card*>(data)->send({{"cmd", "pairing"}, {"action", "start"}});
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
        const bool any_paired = std::any_of(touch.begin(), touch.end(), [](const Json& item) { return truth(item, "paired"); });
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
        } else if (mode == "auto") {
            action = quest ? "quest" : "frame";
            if (quest && status.value("watching_quest", "") == "listening") advice = "Press a Touch Plus button to switch.";
            if (quest && status.value("watching_quest", "") == "paused") advice = "Keep the Frames still, then press a Touch Plus button.";
            if (!quest && truth(status, "watching_frame")) advice = "Press a Frame controller button to switch.";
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
        if (!quest && controllers.empty())
            controllers = Json::array({{{"side", "left"}, {"unknown", true}}, {{"side", "right"}, {"unknown", true}}});
        for (size_t i = 0; i < std::size(rows); ++i) {
            auto& row = rows[i];
            gtk_widget_set_visible(row.widget, i < controllers.size());
            if (i >= controllers.size()) continue;
            const auto& item = controllers[i];
            const auto hand = item.value("side", "");
            const auto just_paired = pairing.value("paired", Json::array());
            if (quest && pairing_now) {
                if (pairing.value("side", Json()) == hand) row.update(item, "Pairing…", "nt-wait-c", true, true);
                else if (truth(item, "paired") || std::find(just_paired.begin(), just_paired.end(), hand) != just_paired.end())
                    row.update(item, "Paired", palette, true);
                else row.update(item, "Searching…", "nt-wait-c", false, true);
            } else if (quest && !truth(item, "paired")) row.update(item, "Not paired", "nt-off-c", false, false, {}, false, true);
            else if (truth(item, "unknown")) row.update(item, "Not found yet", "nt-off-c");
            else if (truth(item, "connected")) {
                auto charge = optional<double>(item, "battery");
                if (quest && charge) *charge /= 100;
                row.update(item, "Connected", palette, true, false, charge, truth(item, "charging"));
            } else if (quest && active) {
                row.update(item, starting ? "Starting…" : "Press a button to connect", "nt-wait-c", false, true);
            } else if (!quest && truth(item, "advertising")) {
                row.update(item, "Waking up", palette, true, true);
            } else row.update(item, "Asleep", "nt-off-c");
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
            heading = pairing_now ? "Pairing Touch Plus…" : handover ? "Switching to Touch Plus…" : spinning ? "Starting Touch Plus…"
                : using_quest ? "Using Quest Touch Plus" : "Using Steam Frame controllers";
            palette = spinning ? "nt-wait-c" : using_quest ? "nt-quest-c" : "nt-frame-c";
            if (pairing.value("state", "") == "failed")
                warnings.emplace_back("No Touch Plus was paired.",
                    "Hold Menu and Y (left) or Meta and B (right) until the light blinks, then press Pair.");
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
            return FALSE;
        }), this);
        gtk_window_set_title(GTK_WINDOW(window), "Nice Touch");
        gtk_window_set_default_size(GTK_WINDOW(window), 1000, 600);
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
        add(body, status);
        add(body, problems);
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
        gtk_window_present(GTK_WINDOW(window));
    }
    ~Window() { if (timer) g_source_remove(timer); }
};
}

int main(int argc, char** argv) {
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
