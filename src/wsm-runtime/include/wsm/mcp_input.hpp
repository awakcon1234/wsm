#pragma once
// Keyboard and pointer helpers for the MCP server's input tools: key names to QEMU key codes
// (qcodes), and screenshot pixels to QEMU's absolute pointer range. Pure, unit-tested.

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

namespace wsm::mcp::input {

inline std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// One printable character to its qcode on a US layout; shift: needs Shift.
inline bool char_qcode(char c, std::string& qcode, bool& shift) {
    static const char* kShifted = "~!@#$%^&*()_+{}|:\"<>?";
    static const char* kBase    = "`1234567890-=[]\\;',./";
    shift = false;
    if (c >= 'a' && c <= 'z') { qcode = std::string(1, c); return true; }
    if (c >= 'A' && c <= 'Z') { qcode = std::string(1, static_cast<char>(c - 'A' + 'a')); shift = true; return true; }
    if (c >= '0' && c <= '9') { qcode = std::string(1, c); return true; }
    if (c == ' ') { qcode = "spc"; return true; }
    if (c == '\n') { qcode = "ret"; return true; }
    if (c == '\t') { qcode = "tab"; return true; }
    const char* p = nullptr;
    for (const char* s = kShifted; *s; ++s) if (*s == c) { p = kBase + (s - kShifted); shift = true; break; }
    const char base = p ? *p : c;
    switch (base) {
        case '`': qcode = "grave_accent"; return true;
        case '-': qcode = "minus"; return true;
        case '=': qcode = "equal"; return true;
        case '[': qcode = "bracket_left"; return true;
        case ']': qcode = "bracket_right"; return true;
        case '\\': qcode = "backslash"; return true;
        case ';': qcode = "semicolon"; return true;
        case '\'': qcode = "apostrophe"; return true;
        case ',': qcode = "comma"; return true;
        case '.': qcode = "dot"; return true;
        case '/': qcode = "slash"; return true;
        default:
            if (p && base >= '0' && base <= '9') { qcode = std::string(1, base); return true; }
            return false;
    }
}

// A key name ("cmd", "return", "f5", "a", "?", "pagedown") to its qcode. Modifiers report
// is_modifier. Unknown names fail.
inline bool key_qcode(const std::string& name, std::string& qcode, bool& shift, bool& is_modifier) {
    shift = false;
    is_modifier = false;
    if (name.size() == 1) return char_qcode(name[0], qcode, shift);
    const std::string n = lower(name);
    struct Alias { const char* name; const char* qcode; bool modifier; };
    static const Alias kAliases[] = {
        {"cmd", "meta_l", true}, {"command", "meta_l", true}, {"meta", "meta_l", true}, {"super", "meta_l", true},
        {"win", "meta_l", true}, {"rcmd", "meta_r", true},
        {"ctrl", "ctrl", true}, {"control", "ctrl", true}, {"rctrl", "ctrl_r", true},
        {"alt", "alt", true}, {"option", "alt", true}, {"opt", "alt", true}, {"ralt", "alt_r", true},
        {"shift", "shift", true}, {"rshift", "shift_r", true},
        {"return", "ret", false}, {"enter", "ret", false}, {"ret", "ret", false}, {"kp_enter", "kp_enter", false},
        {"tab", "tab", false}, {"esc", "esc", false}, {"escape", "esc", false},
        {"space", "spc", false}, {"spc", "spc", false},
        {"backspace", "backspace", false}, {"delete", "backspace", false},   // the Mac "delete" key
        {"forwarddelete", "delete", false}, {"forward_delete", "delete", false}, {"del", "delete", false},
        {"up", "up", false}, {"down", "down", false}, {"left", "left", false}, {"right", "right", false},
        {"arrowup", "up", false}, {"arrowdown", "down", false}, {"arrowleft", "left", false}, {"arrowright", "right", false},
        {"home", "home", false}, {"end", "end", false},
        {"pageup", "pgup", false}, {"pgup", "pgup", false}, {"pagedown", "pgdn", false}, {"pgdn", "pgdn", false},
        {"insert", "insert", false}, {"capslock", "caps_lock", false}, {"caps_lock", "caps_lock", false},
        {"minus", "minus", false}, {"equal", "equal", false}, {"plus", "equal", false},
        {"comma", "comma", false}, {"period", "dot", false}, {"dot", "dot", false}, {"slash", "slash", false},
        {"backslash", "backslash", false}, {"semicolon", "semicolon", false}, {"quote", "apostrophe", false},
        {"apostrophe", "apostrophe", false}, {"grave", "grave_accent", false}, {"backtick", "grave_accent", false},
        {"bracketleft", "bracket_left", false}, {"bracketright", "bracket_right", false},
        {"volumeup", "volumeup", false}, {"volumedown", "volumedown", false}, {"mute", "audiomute", false},
    };
    for (const auto& a : kAliases) {
        if (n == a.name) {
            qcode = a.qcode;
            is_modifier = a.modifier;
            if (n == "plus") shift = true;
            return true;
        }
    }
    if (n.size() >= 2 && n.size() <= 3 && n[0] == 'f') {
        const int k = std::atoi(n.c_str() + 1);
        if (k >= 1 && k <= 20 && std::to_string(k) == n.substr(1)) { qcode = n; return true; }
    }
    if (n.rfind("qcode:", 0) == 0 && n.size() > 6) { qcode = n.substr(6); return true; }   // raw QEMU key code
    return false;
}

// "cmd+shift+t", "ctrl+c", "cmd++" -> qcodes to press together, modifiers first.
// Error text in error on failure.
inline bool parse_combo(const std::string& combo, std::vector<std::string>& qcodes, std::string& error) {
    qcodes.clear();
    std::vector<std::string> parts;
    std::string cur;
    for (size_t i = 0; i < combo.size(); ++i) {
        const char c = combo[i];
        if (c == '+' && !cur.empty()) { parts.push_back(cur); cur.clear(); }
        else if (c == '+' && cur.empty() && i + 1 == combo.size()) cur = "+";   // "cmd++": the + key
        else if (c == ' ' && combo.size() > 1) continue;   // "cmd + s"; a lone " " is the space bar
        else cur += c;
    }
    if (!cur.empty()) parts.push_back(cur);
    if (parts.empty()) { error = "empty key combination"; return false; }

    std::vector<std::string> mods, keys;
    bool need_shift = false;
    for (const auto& p : parts) {
        std::string q;
        bool shift = false, modifier = false;
        if (!key_qcode(p, q, shift, modifier)) { error = "unknown key '" + p + "'"; return false; }
        if (shift) need_shift = true;
        (modifier ? mods : keys).push_back(q);
    }
    if (need_shift && std::find(mods.begin(), mods.end(), "shift") == mods.end()) mods.push_back("shift");
    for (auto& m : mods) qcodes.push_back(m);
    for (auto& k : keys) qcodes.push_back(k);
    return true;
}

// Text that QEMU key events can type on a US layout (printable ASCII, newline, tab).
inline bool typeable(const std::string& text) {
    for (char c : text) {
        std::string q;
        bool shift = false;
        if (!char_qcode(c, q, shift)) return false;
    }
    return true;
}

// Where the last screenshot came from: the screen region it shows (in screen pixels) and the
// size it was delivered at. Coordinates in the screenshot map back to screen pixels.
struct ShotFrame {
    int screen_width = 0, screen_height = 0;   // the whole framebuffer
    int region_x = 0, region_y = 0, region_width = 0, region_height = 0;
    int image_width = 0, image_height = 0;
    bool valid() const { return screen_width > 0 && image_width > 0 && region_width > 0; }
};

inline void screenshot_to_screen(const ShotFrame& f, double x, double y, double& sx, double& sy) {
    if (!f.valid()) { sx = x; sy = y; return; }
    sx = f.region_x + x * f.region_width / static_cast<double>(f.image_width);
    sy = f.region_y + y * f.region_height / static_cast<double>(f.image_height);
}

// Screen pixel to QEMU's absolute axis value (0..32767 across the framebuffer).
inline int to_abs(double pixel, int size) {
    if (size <= 1) return 0;
    const double v = std::round(pixel * 32767.0 / (size - 1));
    return static_cast<int>(std::clamp(v, 0.0, 32767.0));
}

} // namespace wsm::mcp::input
