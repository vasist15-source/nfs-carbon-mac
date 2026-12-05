// settings_menu.cpp - see settings_menu.h. Test72 (NFSMW graphics/mods plan, Revision 3, slice 1).
#include "settings_menu.h"
#include "controls_settings.h"
#include "display_settings.h"
#include "game_config.h"
#include "mods_internal.h"
#include "../runtime/mods_seam.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>

#ifndef RECOMP_SETTINGS_PAGE_TABS
#define RECOMP_SETTINGS_PAGE_TABS 0
#endif

// Update now lives in the macOS host (host/sdl/update_mac.mm); elsewhere these weak defaults hide the row.
extern "C" __attribute__((weak)) int host_update_available(void) {
    return 0;
}
extern "C" __attribute__((weak)) void host_update_activate(void) {}
extern "C" __attribute__((weak)) void host_update_status(char *text, size_t cap) {
    if (text && cap)
        text[0] = 0;
}
extern "C" __attribute__((weak)) void host_update_detail(char *text, size_t cap) {
    if (text && cap)
        text[0] = 0;
}

namespace {

enum Source : uint8_t {
    SRC_HEADER,
    SRC_DISPLAY,
    SRC_CONTROLS,
    SRC_SETTING,
    SRC_MENU,
    SRC_APPLY,
    SRC_DISCARD,
    SRC_RESTORE_LOOK, // Test85: Restore appearance defaults (group graphics.appearance)
    SRC_RESTORE_GFX,  // Test85: Restore graphics defaults (image quality + appearance, not display/resolution)
    SRC_RESTORE_GROUP, // Test85: a Mods page section's Restore defaults (index: kModGroups entry)
    SRC_UPDATE,        // Update now (host/sdl/update_mac.mm): check, download, quit and update
};
struct Item {
    Source src;
    uint32_t index = 0; // display/controls row, settings entry, menu entry
    std::string title;  // headers
};

bool g_open = false;
int g_tab = 0;
size_t g_cursor = 0; // index into the current tab's items
// The Graphics draft: "d:<display row>" or "s:<mod id>/<key>" -> the value Apply will commit.
std::map<std::string, int64_t> g_draft;
std::string g_status;
// The keyboard and pad reach the menu on the input thread; the presenter snapshots it on the thread
// that seals a frame. One lock, recursive because a mod action may open or close the page.
std::recursive_mutex g_mu;
bool g_applying = false; // Apply was chosen off the main thread and waits for its next frame
std::mutex g_main_mu;    // the calls waiting for the main thread
std::vector<std::function<void()>> g_main_calls;
std::atomic<bool> g_main_waiting{false};
#ifdef POPM_TESTING
bool g_force_enabled = false;
#endif
const char *const kTabs[] = {"Graphics", "Mods", "Controls"};
constexpr int kTabCount = 3;

struct Setting {
    uint32_t entry = 0, owner = 0;
    const char *mod_id = "", *key = "", *label = "", *group = "", *help = "", *apply = "", *choices = "",
               *unit = "";
    int32_t kind = 0;
    int64_t value = 0, mn = 0, mx = 0, step = 1;
};
bool setting(uint32_t i, Setting *s) {
    s->entry = i;
    if (!mods_settings_entry(i, &s->owner, &s->mod_id, &s->key, &s->label, &s->kind, &s->value, &s->mn,
                             &s->mx))
        return false;
    mods_settings_presentation(i, &s->step, &s->unit);
    mods_settings_meta(i, &s->group, &s->help, &s->apply, &s->choices);
    for (const char **p : {&s->mod_id, &s->key, &s->label, &s->group, &s->help, &s->apply, &s->choices, &s->unit})
        if (!*p)
            *p = "";
    if (s->step < 1)
        s->step = 1;
    return true;
}
std::string draft_key(const Setting &s) {
    return std::string("s:") + s.mod_id + "/" + s.key;
}
std::string draft_key(int display_row) {
    return "d:" + std::to_string(display_row);
}
bool drafted(const Setting &s) {
    return !strcmp(s.apply, "renderer");
}
bool drafted(int display_row) {
    return display_row == DISPLAY_FILTERING;
}
// Test85: the Graphics page's Appearance section (manifest group "graphics.appearance").
bool appearance_setting(const Setting &s) {
    return !strcmp(s.group, "graphics.appearance");
}
// What "Restore graphics defaults" covers: World filtering, and every Graphics setting that applies now or at
// Apply. Not the display rows (window, frame limit, overlay) and not settings that need a restart (resolution,
// widescreen): those are the player's setup, not graphics quality.
bool restorable(const Setting &s) {
    return !strcmp(s.apply, "renderer") || !strcmp(s.apply, "live");
}
int tab_of(const Setting &s) {
    if (!strncmp(s.group, "graphics", 8))
        return 0;
    if (!strcmp(s.group, "controls"))
        return 2;
    return 1;
}

// Mods page groups in the plan's order; anything else lands under Other.
struct Group {
    const char *id, *title;
};
const Group kModGroups[] = {
    {"visual", "Visual restorations and enhancements"},
    {"feedback", "Controller feedback"},
    {"career", "Career and customization"},
    {"unlocks", "Unlocks"},
    {"races", "Races and pursuits"},
    {"driving", "Driving"},
    {"world", "World and weather"},
    {"cheats", "Cheats"},
    {"audio", "Audio"},
    {"fixes", "Verified fixes and compatibility"},
    {"", "Other"},
    {"diagnostics", "Diagnostics"},
};
bool known_group(const char *g) {
    for (const Group &k : kModGroups)
        if (*k.id && !strcmp(k.id, g))
            return true;
    return false;
}

std::vector<Item> build(int tab) {
    std::vector<Item> v;
    auto header = [&](const char *t) { v.push_back({SRC_HEADER, 0, t}); };
    const uint32_t count = mods_settings_entry_count();
    auto settings_in = [&](auto pred) {
        for (uint32_t i = 0; i < count; ++i) {
            Setting s;
            if (setting(i, &s) && s.owner != MODS_OWNER_RUNTIME && pred(s))
                v.push_back({SRC_SETTING, i, {}});
        }
    };
    if (tab == 0) {
        header("Display");
        for (int r : {DISPLAY_WINDOW, DISPLAY_FPS, DISPLAY_OVERLAY})
            if (mods_display_row_applies(DisplayRow(r)))
                v.push_back({SRC_DISPLAY, uint32_t(r), {}});
        header("Image quality");
        if (mods_display_row_applies(DISPLAY_FILTERING))
            v.push_back({SRC_DISPLAY, uint32_t(DISPLAY_FILTERING), {}});
        settings_in([](const Setting &s) { return tab_of(s) == 0 && !appearance_setting(s); });
        const size_t mark = v.size();
        header("Appearance");
        settings_in([](const Setting &s) { return appearance_setting(s); });
        const bool looks = v.size() > mark + 1;
        if (!looks)
            v.pop_back();
        header("Defaults");
        if (looks)
            v.push_back({SRC_RESTORE_LOOK, 0, {}});
        v.push_back({SRC_RESTORE_GFX, 0, {}});
        v.push_back({SRC_APPLY, 0, {}});
        v.push_back({SRC_DISCARD, 0, {}});
    } else if (tab == 1) {
        if (host_update_available()) {
            header("Updates");
            v.push_back({SRC_UPDATE, 0, {}});
        }
        if (mods_menu_entry_count()) {
            header("Mod actions");
            for (uint32_t i = 0; i < mods_menu_entry_count(); ++i)
                v.push_back({SRC_MENU, i, {}});
        }
        for (size_t gi = 0; gi < sizeof kModGroups / sizeof kModGroups[0]; ++gi) {
            const Group &g = kModGroups[gi];
            const size_t mark = v.size();
            header(g.title);
            settings_in([&](const Setting &s) {
                return tab_of(s) == 1 && (*g.id ? !strcmp(s.group, g.id) : !known_group(s.group));
            });
            if (v.size() == mark + 1)
                v.pop_back(); // an empty group shows no header
            else
                v.push_back({SRC_RESTORE_GROUP, uint32_t(gi), {}});
        }
    } else {
        if (mods_settings_row_listed(DISPLAY_CONTROLS_BIT)) {
            header("On-screen controls");
            for (int r = 0; r < CONTROLS_ROW_COUNT; ++r)
                v.push_back({SRC_CONTROLS, uint32_t(r), {}});
        }
        const size_t mark = v.size();
        header("Controller");
        settings_in([](const Setting &s) { return tab_of(s) == 2; });
        if (v.size() == mark + 1)
            v.pop_back();
    }
    return v;
}
bool selectable(const Item &it) {
    return it.src != SRC_HEADER;
}

const char *const kFiltering[] = {"Game's own", "Trilinear", "4x anisotropic", "8x anisotropic",
                                  "16x anisotropic"};
int display_draft_or_value(int row) {
    auto it = g_draft.find(draft_key(row));
    return it != g_draft.end() ? int(it->second) : mods_display_value(DisplayRow(row));
}
int64_t setting_draft_or_value(const Setting &s) {
    auto it = g_draft.find(draft_key(s));
    return it != g_draft.end() ? it->second : s.value;
}
std::string choice(const char *choices, int64_t index) {
    const char *p = choices;
    for (int64_t i = 0; *p && i < index; ++i) {
        p = strchr(p, '|');
        if (!p)
            return "";
        ++p;
    }
    const char *end = strchr(p, '|');
    return end ? std::string(p, end) : std::string(p);
}
std::string amount(int64_t value, const char *unit) {
    char digits[32];
    const uint64_t m = value < 0 ? uint64_t(0) - uint64_t(value) : uint64_t(value);
    snprintf(digits, sizeof digits, "%llu", (unsigned long long)m);
    std::string grouped;
    const size_t n = strlen(digits);
    for (size_t i = 0; i < n; ++i) {
        if (i && (n - i) % 3 == 0)
            grouped += ',';
        grouped += digits[i];
    }
    return std::string(value < 0 ? "-" : "") + unit + grouped;
}
std::string setting_value_text(const Setting &s, int64_t v) {
    if (s.kind == POP_SETTING_BOOL)
        return v ? "On" : "Off";
    if (*s.choices)
        return choice(s.choices, v - s.mn);
    if (*s.unit)
        return amount(v, s.unit);
    return std::to_string(v);
}
const char *timing_text(const char *apply) {
    if (!strcmp(apply, "live"))
        return "Applies now";
    if (!strcmp(apply, "renderer"))
        return "Applies when you choose Apply";
    if (!strcmp(apply, "next_screen"))
        return "Applies at the next screen or load";
    if (!strcmp(apply, "next_event"))
        return "Applies to the next eligible event";
    if (!strcmp(apply, "new_career"))
        return "New careers only";
    if (!strcmp(apply, "restart"))
        return "Applies after restarting the game";
    if (!strcmp(apply, "game_video"))
        return "Applies when a detail level is chosen in the game's Video menu";
    return "";
}
// Display rows read "Label: value"; controls rows pad the label to a column ("%-22s %s").
void split_line(const std::string &line, std::string *label, std::string *value) {
    size_t c = line.find(": "), skip = 2;
    if (c == std::string::npos) {
        c = line.find("  ");
        skip = 2;
    }
    if (c == std::string::npos) {
        *label = line;
        value->clear();
        return;
    }
    *label = line.substr(0, c);
    size_t v = c + skip;
    while (v < line.size() && line[v] == ' ')
        ++v;
    *value = line.substr(v);
}

MenuLine line_for(const Item &it) {
    MenuLine l;
    switch (it.src) {
    case SRC_HEADER:
        l.kind = MenuLine::HEADER;
        l.label = it.title;
        l.enabled = false;
        break;
    case SRC_DISPLAY: {
        const int row = int(it.index);
        l.adjustable = true;
        if (row == DISPLAY_FILTERING) {
            const int v = std::clamp(display_draft_or_value(row), 0, 4);
            l.label = "World filtering";
            l.value = kFiltering[v];
            l.pending = v != mods_display_value(DISPLAY_FILTERING);
            l.help = "Sharper road, wall and terrain textures at an angle. \"Game's own\" keeps the filtering "
                     "the game asks for; 4x-16x apply that anisotropy to every world texture, Trilinear "
                     "turns it off. Text, the HUD, movies, shadows and lighting are not affected.";
            l.timing = timing_text("renderer");
        } else {
            split_line(mods_display_line(DisplayRow(row)), &l.label, &l.value);
            l.timing = timing_text("live");
            if (row == DISPLAY_WINDOW)
                l.help = "Window, borderless full screen or full screen.";
            else if (row == DISPLAY_FPS)
                l.help = "The presented frame limit (60 is the default). The game itself keeps running at 60 Hz. "
                         "120 FPS is experimental: the original game was authored around 60 Hz, and above 60 FPS "
                         "some cinematics, vehicle poses or animations may render incorrectly.";
            else if (row == DISPLAY_OVERLAY)
                l.help = "Frame counters or a frame-time graph in a corner (F11 cycles it too).";
        }
        break;
    }
    case SRC_CONTROLS:
        split_line(mods_controls_line(ControlsRow(it.index)), &l.label, &l.value);
        l.adjustable = it.index != CONTROLS_EDIT_ROW;
        l.timing = timing_text("live");
        break;
    case SRC_SETTING: {
        Setting s;
        if (!setting(it.index, &s))
            break;
        const int64_t v = setting_draft_or_value(s);
        l.label = s.label;
        l.value = setting_value_text(s, v);
        l.pending = v != s.value;
        l.help = s.help;
        l.timing = timing_text(s.apply);
        l.adjustable = true;
        break;
    }
    case SRC_MENU: {
        uint32_t owner = 0;
        const char *path = nullptr, *label = nullptr;
        mods_menu_entry(it.index, &owner, &path, &label);
        l.label = label ? label : "";
        l.value = ">";
        break;
    }
    case SRC_UPDATE: {
        char status[96], detail[320];
        host_update_status(status, sizeof status);
        host_update_detail(detail, sizeof detail);
        l.label = "Update now";
        l.value = status;
        l.help = detail;
        break;
    }
    case SRC_APPLY:
        l.kind = MenuLine::ACTION;
        l.label = "Apply";
        l.enabled = !g_draft.empty();
        l.help = "Commit the changes marked with a dot.";
        break;
    case SRC_DISCARD:
        l.kind = MenuLine::ACTION;
        l.label = "Discard";
        l.enabled = !g_draft.empty();
        l.help = "Forget the changes not yet applied.";
        break;
    case SRC_RESTORE_LOOK:
        l.kind = MenuLine::ACTION;
        l.label = "Restore appearance defaults";
        l.help = "Marks the Appearance section's default values (the Definitive look) as changes; Apply commits them. "
                 "Quality, anti-aliasing, filtering, resolution and the frame limit stay as they are.";
        break;
    case SRC_RESTORE_GROUP:
        l.kind = MenuLine::ACTION;
        l.label = "Restore this section's defaults";
        l.list_only = true;
        l.help = std::string("Marks the default values of \"") + kModGroups[it.index].title +
                 "\" as changes; Apply commits them, Discard forgets them. Other sections stay as they are.";
        break;
    case SRC_RESTORE_GFX:
        l.kind = MenuLine::ACTION;
        l.label = "Restore graphics defaults";
        l.help = "Marks the default values of World filtering, Quality, anti-aliasing and the Appearance section as "
                 "changes; Apply commits them. The window mode, resolution and frame limit stay as they are.";
        break;
    }
    return l;
}

void fix_cursor(const std::vector<Item> &v, int dir) {
    if (v.empty()) {
        g_cursor = 0;
        return;
    }
    if (g_cursor >= v.size())
        g_cursor = v.size() - 1;
    for (size_t n = 0; n < v.size() && !selectable(v[g_cursor]); ++n)
        g_cursor = dir >= 0 ? (g_cursor + 1) % v.size() : (g_cursor + v.size() - 1) % v.size();
}

int64_t stepped(int64_t value, int64_t mn, int64_t mx, int64_t step, int delta, bool wrap) {
    if (delta > 0)
        return value >= mx ? (wrap ? mn : mx) : (uint64_t(mx) - uint64_t(value) <= uint64_t(step) ? mx : value + step);
    return value <= mn ? (wrap ? mx : mn) : (uint64_t(value) - uint64_t(mn) <= uint64_t(step) ? mn : value - step);
}

void set_draft(const std::string &key, int64_t value, int64_t committed) {
    if (value == committed)
        g_draft.erase(key);
    else
        g_draft[key] = value;
}

void adjust(const Item &it, int delta, bool from_enter) {
    switch (it.src) {
    case SRC_DISPLAY: {
        const int row = int(it.index);
        if (drafted(row)) {
            const int v = int(stepped(display_draft_or_value(row), 0, 4, 1, delta, from_enter));
            set_draft(draft_key(row), v, mods_display_value(DisplayRow(row)));
        } else {
            mods_menu_main_thread_call([row, delta] { mods_display_nudge(DisplayRow(row), delta); });
        }
        break;
    }
    case SRC_CONTROLS:
        if (it.index == CONTROLS_EDIT_ROW) {
            if (from_enter)
                mods_controls_nudge(ControlsRow(it.index), +1);
        } else {
            mods_controls_nudge(ControlsRow(it.index), delta);
        }
        break;
    case SRC_SETTING: {
        Setting s;
        if (!setting(it.index, &s))
            break;
        const int64_t cur = drafted(s) ? setting_draft_or_value(s) : s.value;
        const bool wrap = from_enter && *s.choices;
        int64_t want = s.kind == POP_SETTING_BOOL ? !cur : stepped(cur, s.mn, s.mx, s.step, delta, wrap);
        // A retired choice keeps its value slot (saved profiles still hold it) with an empty label; stepping passes
        // over it (for example a look a game has since removed).
        for (int64_t guard = s.mx - s.mn; s.kind != POP_SETTING_BOOL && *s.choices && guard > 0 && want != cur &&
                                          choice(s.choices, std::clamp(want, s.mn, s.mx) - s.mn).empty();
             --guard)
            want = stepped(want, s.mn, s.mx, s.step, delta, wrap);
        want = std::clamp(want, s.mn, s.mx);
        if (drafted(s))
            set_draft(draft_key(s), want, s.value);
        else {
            g_draft.erase(draft_key(s)); // a Restore's draft of this live setting gives way to the edit
            mods_settings_set(s.owner, s.key, want);
        }
        break;
    }
    default:
        break;
    }
}

#ifdef POPM_TESTING
double g_test_seconds = -1;   // mods_menu_clock_for_test: a set clock for the watchdog tests
int g_test_pause_setting = -1;
#endif
double menu_seconds() {
#ifdef POPM_TESTING
    if (g_test_seconds >= 0)
        return g_test_seconds;
#endif
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
// NFSMW 3.0.4 (D-202 item 4, runtime/guest_pause.h): when the current pause began (0: not paused). The Apply
// watchdog below counts only time the game ran: it does not fire during a pause, and a pause moves the Apply's
// time forward by the paused part, so 20 s of running still prove it.
double g_paused_since = 0;
// Test85: last-known-good. When the Apply that recorded them happened (0: none pending).
double g_pending_since = 0;
void record_previous() {
    std::vector<std::pair<std::string, int64_t>> previous;
    const uint32_t count = mods_settings_entry_count();
    for (const auto &kv : g_draft) {
        const std::string &key = kv.first;
        if (key.rfind("d:", 0) == 0) {
            if (std::stoi(key.substr(2)) == DISPLAY_FILTERING)
                previous.push_back({std::string("host.display/") + RECOMP_SETTINGS_FILTERING_KEY,
                                    mods_display_value(DISPLAY_FILTERING)});
            continue;
        }
        for (uint32_t i = 0; i < count; ++i) {
            Setting s;
            if (setting(i, &s) && draft_key(s) == key) {
                previous.push_back({std::string(s.mod_id) + "/" + s.key, s.value});
                break;
            }
        }
    }
    mods_cpp_settings_mark_pending(previous);
    g_pending_since = previous.empty() ? 0 : menu_seconds();
}

void apply_draft() {
    if (g_draft.empty())
        return;
    record_previous();
    int applied = 0;
    const uint32_t count = mods_settings_entry_count();
    for (const auto &[key, value] : g_draft) {
        if (key.rfind("d:", 0) == 0) {
            const PopModStatus st = mods_display_set(DisplayRow(std::stoi(key.substr(2))), int(value));
            if (st == POP_OK)
                ++applied;
            else
                printf("mods: settings menu could not apply %s=%lld (status %d)\n", key.c_str(), (long long)value,
                       int(st));
            continue;
        }
        for (uint32_t i = 0; i < count; ++i) {
            Setting s;
            if (setting(i, &s) && draft_key(s) == key && mods_settings_set(s.owner, s.key, value) == POP_OK) {
                ++applied;
                break;
            }
        }
    }
    const size_t total = g_draft.size();
    g_draft.clear();
    char line[96];
    if (applied == int(total))
        snprintf(line, sizeof line, "Applied %d change%s.", applied, applied == 1 ? "" : "s");
    else
        snprintf(line, sizeof line, "Applied %d of %zu changes.", applied, total);
    g_status = line;
    printf("mods: settings menu applied %d of %zu graphics changes\n", applied, total);
    fflush(stdout);
}

void request_apply() {
    if (g_draft.empty())
        return;
    if (mods_host_on_main_thread()) {
        apply_draft();
        return;
    }
    g_applying = true;
    g_status = "Applying...";
    mods_menu_main_thread_call([] {
        std::lock_guard lock(g_mu);
        g_applying = false;
        apply_draft();
    });
}

// Test85: draft the defaults (Apply commits them, Discard forgets them).
void restore_defaults(bool appearance_only) {
    int n = 0;
    if (!appearance_only && mods_display_row_applies(DISPLAY_FILTERING)) {
        set_draft(draft_key(DISPLAY_FILTERING), 0, mods_display_value(DISPLAY_FILTERING));
        ++n;
    }
    const uint32_t count = mods_settings_entry_count();
    for (uint32_t i = 0; i < count; ++i) {
        Setting s;
        int64_t def = 0;
        if (!setting(i, &s) || s.owner == MODS_OWNER_RUNTIME || tab_of(s) != 0 || !mods_settings_default(i, &def))
            continue;
        if (appearance_only ? !appearance_setting(s) : !restorable(s))
            continue;
        set_draft(draft_key(s), std::clamp(def, s.mn, s.mx), s.value);
        ++n;
    }
    g_status = g_draft.empty() ? "Already at the defaults."
                               : std::string(appearance_only ? "Appearance" : "Graphics") +
                                     " defaults marked; choose Apply to use them.";
    printf("mods: settings menu restore %s defaults: %d settings, %zu changes drafted\n",
           appearance_only ? "appearance" : "graphics", n, g_draft.size());
    fflush(stdout);
}

// Test85: a Mods page section's defaults, drafted the same way.
void restore_group(size_t gi) {
    const Group &g = kModGroups[gi];
    const uint32_t count = mods_settings_entry_count();
    int n = 0;
    for (uint32_t i = 0; i < count; ++i) {
        Setting s;
        int64_t def = 0;
        if (!setting(i, &s) || s.owner == MODS_OWNER_RUNTIME || tab_of(s) != 1 || !mods_settings_default(i, &def))
            continue;
        if (*g.id ? strcmp(s.group, g.id) != 0 : known_group(s.group))
            continue;
        set_draft(draft_key(s), std::clamp(def, s.mn, s.mx), s.value);
        ++n;
    }
    g_status = g_draft.empty() ? "Already at the defaults." : std::string(g.title) + " defaults marked; choose Apply to use them.";
    printf("mods: settings menu restore \"%s\" defaults: %d settings, %zu changes drafted\n", g.title, n, g_draft.size());
    fflush(stdout);
}

// Enter, or a click on the line.
void activate(const Item &it) {
    if (it.src == SRC_RESTORE_LOOK || it.src == SRC_RESTORE_GFX) {
        restore_defaults(it.src == SRC_RESTORE_LOOK);
        return;
    }
    if (it.src == SRC_RESTORE_GROUP) {
        restore_group(it.index);
        return;
    }
    if (it.src == SRC_APPLY)
        request_apply();
    else if (it.src == SRC_DISCARD) {
        g_status = g_draft.empty() ? "" : "Discarded the changes.";
        g_draft.clear();
    } else if (it.src == SRC_MENU)
        mods_menu_activate(it.index);
    else if (it.src == SRC_UPDATE)
        host_update_activate();
    else
        adjust(it, +1, true);
}

void show_tab(int tab) {
    g_tab = std::clamp(tab, 0, kTabCount - 1);
    g_cursor = 0;
    fix_cursor(build(g_tab), +1);
    g_status.clear();
}

} // namespace

bool mods_menu_enabled() {
#ifdef POPM_TESTING
    return g_force_enabled;
#else
    return RECOMP_SETTINGS_PAGE_TABS != 0;
#endif
}

void mods_menu_open(int tab) {
    std::lock_guard lock(g_mu);
    g_open = true;
    g_tab = std::clamp(tab, 0, kTabCount - 1);
    g_cursor = 0;
    g_status.clear();
    fix_cursor(build(g_tab), +1);
}

void mods_menu_close() {
    std::lock_guard lock(g_mu);
    if (g_applying) {
        g_open = false; // the chosen Apply still runs at the next frame
        return;
    }
    if (!g_draft.empty()) {
        printf("mods: settings menu closed; %zu unapplied graphics change%s discarded\n", g_draft.size(),
               g_draft.size() == 1 ? "" : "s");
        fflush(stdout);
    } else if (g_open) {
        printf("mods: settings menu closed\n");   // Test93: the record that it closed, and when
        fflush(stdout);
    }
    g_draft.clear();
    g_open = false;
}

bool mods_menu_is_open() {
    std::lock_guard lock(g_mu);
    return g_open;
}

extern "C" bool mods_menu_pause_wanted(void) {
    if (!mods_host_on_main_thread() || !mods_menu_is_open())
        return false;
#ifdef POPM_TESTING
    if (g_test_pause_setting >= 0)
        return g_test_pause_setting != 0;
#endif
    return mods_core_setting("pause_in_menu", 0) != 0;
}

extern "C" void mods_menu_note_pause(bool paused) {
    const double now = menu_seconds();
    if (paused) {
        g_paused_since = now > 0 ? now : 1e-9;
        return;
    }
    if (g_pending_since > 0 && g_paused_since > 0)
        g_pending_since += now - std::max(g_pending_since, g_paused_since);
    g_paused_since = 0;
}

int mods_menu_pending_count() {
    std::lock_guard lock(g_mu);
    return int(g_draft.size());
}

bool mods_menu_key(int dik) {
    std::lock_guard lock(g_mu);
    if (!g_open)
        return false;
    std::vector<Item> v = build(g_tab);
    fix_cursor(v, +1);
    const Item *cur = g_cursor < v.size() ? &v[g_cursor] : nullptr;
    switch (dik) {
    case 0xc8: // UP
        if (!v.empty()) {
            size_t c = g_cursor;
            do
                c = (c + v.size() - 1) % v.size();
            while (c != g_cursor && !selectable(v[c]));
            g_cursor = c;
        }
        break;
    case 0xd0: // DOWN
        if (!v.empty()) {
            size_t c = g_cursor;
            do
                c = (c + 1) % v.size();
            while (c != g_cursor && !selectable(v[c]));
            g_cursor = c;
        }
        break;
    case 0xcb: // LEFT
    case 0xcd: // RIGHT
        if (cur)
            adjust(*cur, dik == 0xcd ? +1 : -1, false);
        g_status.clear();
        break;
    case 0x1c: // RETURN
        if (cur)
            activate(*cur);
        break;
    case MENU_KEY_TAB_PREV:
    case MENU_KEY_TAB_NEXT:
    case MENU_KEY_TAB:
        show_tab((g_tab + (dik == MENU_KEY_TAB_PREV ? kTabCount - 1 : 1)) % kTabCount);
        break;
    case 0x01: // ESCAPE
        mods_menu_close();
        break;
    default:
        return true; // the menu owns the keyboard while it is open
    }
    return true;
}

void mods_menu_set_tab(int tab) {
    std::lock_guard lock(g_mu);
    if (g_open && tab != g_tab)
        show_tab(tab);
}

bool mods_menu_pointer_line(int tab, size_t line, int action) {
    std::lock_guard lock(g_mu);
    if (!g_open || tab != g_tab)
        return false;
    std::vector<Item> v = build(g_tab);
    if (line >= v.size() || !selectable(v[line]))
        return false;
    if (action == MENU_POINT_PRESS) {
        activate(v[line]);
        return true;
    }
    g_cursor = line;
    switch (action) {
    case MENU_POINT_ACTIVATE:
        activate(v[line]);
        break;
    case MENU_POINT_DECREASE:
    case MENU_POINT_INCREASE:
        if (v[line].src == SRC_APPLY || v[line].src == SRC_DISCARD || v[line].src == SRC_MENU ||
            v[line].src == SRC_RESTORE_LOOK || v[line].src == SRC_RESTORE_GFX || v[line].src == SRC_RESTORE_GROUP)
            activate(v[line]);
        else
            adjust(v[line], action == MENU_POINT_INCREASE ? +1 : -1, false);
        g_status.clear();
        break;
    default:
        break;
    }
    return true;
}

bool mods_menu_snapshot(MenuSnapshot *out) {
    std::lock_guard lock(g_mu);
    if (!out || !g_open)
        return false;
    *out = MenuSnapshot{};
    out->tab = g_tab;
    out->tabs.assign(std::begin(kTabs), std::end(kTabs));
    std::vector<Item> v = build(g_tab);
    fix_cursor(v, +1);
    for (size_t i = 0; i < v.size(); ++i) {
        MenuLine l = line_for(v[i]);
        l.selected = i == g_cursor;
        if (l.selected)
            out->help = l.help;
        out->lines.push_back(std::move(l));
    }
    if (g_applying) {
        out->status = g_status;
    } else if (!g_draft.empty()) {
        char line[96];
        snprintf(line, sizeof line, "%zu change%s not applied yet: choose Apply or Discard (Esc discards).",
                 g_draft.size(), g_draft.size() == 1 ? "" : "s");
        out->status = line;
    } else {
        out->status = g_status;
    }
    out->prompts = "Keys: Up/Down choose    Left/Right change    Enter select    Tab next page    Esc or F10 close\n"
                   "Mouse: point at a row, click it or its < > arrows, click a page name, wheel scrolls    "
                   "Pad: L1/R1 pages";
    // A content hash: the renderer redraws only when something it would draw changed.
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](const std::string &s) {
        for (unsigned char c : s)
            h = (h ^ c) * 1099511628211ull;
        h = (h ^ 0xff) * 1099511628211ull;
    };
    mix(std::to_string(out->tab));
    for (const MenuLine &l : out->lines) {
        mix(l.label);
        mix(l.value);
        mix(l.timing);
        mix(std::string(1, char('0' + l.selected + 2 * l.pending + 4 * l.enabled)));
    }
    mix(out->help);
    mix(out->status);
    out->generation = h;
    return true;
}

void mods_menu_main_thread_call(std::function<void()> fn) {
    if (mods_host_on_main_thread()) {
        fn();
        return;
    }
    std::lock_guard lock(g_main_mu);
    g_main_calls.push_back(std::move(fn));
    g_main_waiting.store(true, std::memory_order_release);
}

void mods_menu_main_thread_drain() {
    // Test85: 20 s of game frames after an Apply prove it; the recorded previous values are dropped.
    if (g_pending_since > 0 && g_paused_since == 0 && menu_seconds() - g_pending_since > 20.0) {
        g_pending_since = 0;
        mods_settings_clear_pending();
        fflush(stdout);
    }
    if (!g_main_waiting.load(std::memory_order_acquire) || !mods_host_on_main_thread())
        return;
    std::vector<std::function<void()>> calls;
    {
        std::lock_guard lock(g_main_mu);
        calls.swap(g_main_calls);
        g_main_waiting.store(false, std::memory_order_relaxed);
    }
    for (auto &fn : calls)
        fn();
    printf("mods: settings menu ran %zu deferred change%s on the main thread\n", calls.size(),
           calls.size() == 1 ? "" : "s");
    fflush(stdout);
}

#ifdef POPM_TESTING
void mods_menu_enable_for_test(bool on) {
    g_force_enabled = on;
}
void mods_menu_clock_for_test(double seconds) {
    g_test_seconds = seconds;
}
void mods_menu_pause_setting_for_test(int on) {
    g_test_pause_setting = on;
}
double mods_menu_pending_since_for_test() {
    return g_pending_since;
}
void mods_menu_reset_for_test() {
    g_paused_since = 0;
    g_test_seconds = -1;
    g_test_pause_setting = -1;
    std::lock_guard lock(g_mu);
    g_open = false;
    g_tab = 0;
    g_cursor = 0;
    g_draft.clear();
    g_status.clear();
    g_applying = false;
}
#endif
