// MCP tools for the macOS desktop: screenshots, mouse and keyboard (through QEMU on the host,
// so they need no macOS permissions and work everywhere, even the login window and setup
// screens), windows, apps, the accessibility tree and the clipboard.

#include "mcp_internal.hpp"

#include "wsm/daemon_client.hpp"
#include "wsm/qmp_unix.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <sstream>

namespace fs = std::filesystem;

namespace wsm::mcp {

using input::ShotFrame;

namespace {

std::mutex g_frame_mu;
ShotFrame g_frame;      // the latest screenshot of the screen (for screenshot coordinates)
int g_screen_w = 0, g_screen_h = 0;

// ---------------------------------------------------------------------------------
// screen
// ---------------------------------------------------------------------------------

image::Image capture_screen() {
    const std::string file = scratch_dir() + "\\screen-" + std::to_string(GetCurrentThreadId()) + ".ppm";
    std::string err;
    wsm::core::QmpUnixClient qmp;
    bool ok = false;
    for (int attempt = 0; attempt < 4 && !ok; ++attempt) {
        ok = qmp.capture_screendump_ppm(file, err);
        if (!ok) Sleep(200 + attempt * 200);
    }
    if (!ok) throw ToolError("Couldn't capture the screen: " + (err.empty() ? std::string("the runtime's QEMU monitor didn't answer") : err));
    image::Image img;
    for (int i = 0; i < 20; ++i) {   // QEMU writes the file asynchronously on some builds
        if (image::load_ppm(file, img, err)) break;
        Sleep(50);
    }
    std::error_code ec;
    fs::remove(file, ec);
    if (img.empty()) throw ToolError("Couldn't read the screen capture: " + err);
    std::lock_guard<std::mutex> l(g_frame_mu);
    g_screen_w = img.width;
    g_screen_h = img.height;
    return img;
}

void screen_size(int& w, int& h) {
    {
        std::lock_guard<std::mutex> l(g_frame_mu);
        w = g_screen_w; h = g_screen_h;
    }
    if (w > 0 && h > 0) return;
    const image::Image img = capture_screen();
    w = img.width; h = img.height;
}

// JXA: screen size in points, and windows (CGWindowList) with their apps.
const char* kWindowsJxa = R"JXA(
ObjC.import('AppKit'); ObjC.import('CoreGraphics');
function run(argv) {
  const a = JSON.parse(argv[0] || '{}');
  const opts = a.all ? 0 : (1 | 16);   // on screen only, no desktop elements
  const info = ObjC.deepUnwrap(ObjC.castRefToObject($.CGWindowListCopyWindowInfo(opts, 0))) || [];
  const apps = {};
  const running = $.NSWorkspace.sharedWorkspace.runningApplications.js;
  for (const app of running) {
    apps[app.processIdentifier] = { bundle: ObjC.unwrap(app.bundleIdentifier) || '', name: ObjC.unwrap(app.localizedName) || '', active: !!app.active };
  }
  const f = $.NSScreen.mainScreen.frame;
  const wins = [];
  for (const w of info) {
    if (!a.all && w.kCGWindowLayer !== 0) continue;
    const b = w.kCGWindowBounds || {};
    const app = apps[w.kCGWindowOwnerPID] || {};
    wins.push({ id: w.kCGWindowNumber, pid: w.kCGWindowOwnerPID, app: w.kCGWindowOwnerName || app.name || '', bundle_id: app.bundle || '',
                title: w.kCGWindowName || '', x: b.X, y: b.Y, width: b.Width, height: b.Height, layer: w.kCGWindowLayer,
                onscreen: !!w.kCGWindowIsOnscreen, app_active: !!app.active });
  }
  return JSON.stringify({ screen: { width: f.size.width, height: f.size.height }, windows: wins });
}
)JXA";

Value list_windows(bool all) { return jxa_json(kWindowsJxa, obj({{"all", all}}), 30); }

bool matches_app(const Value& w, const std::string& app) {
    if (app.empty()) return true;
    auto lower = [](std::string s) { for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; };
    return lower(w.get_string("bundle_id")) == lower(app) || lower(w.get_string("app")) == lower(app);
}

// Window bounds (points) to screen pixels.
void window_pixels(const Value& snapshot, const Value& w, int fb_w, int& x, int& y, int& width, int& height) {
    const double pts = snapshot["screen"].get_number("width", fb_w);
    const double s = pts > 0 ? fb_w / pts : 1.0;
    x = static_cast<int>(w.get_number("x") * s);
    y = static_cast<int>(w.get_number("y") * s);
    width = static_cast<int>(w.get_number("width") * s);
    height = static_cast<int>(w.get_number("height") * s);
}

ToolResult deliver(const image::Image& shot, const Value& a, const std::string& what, Value info) {
    int w = 0, h = 0;
    const int maxw = static_cast<int>(a.get_int("max_width", 1280));
    const int maxh = static_cast<int>(a.get_int("max_height", 1280));
    image::fit(shot.width, shot.height, maxw, maxh, w, h);
    const image::Image out = image::scale(shot, w, h);
    std::string format = a.get_string("format", "png");
    if (format == "jpg") format = "jpeg";
    const int quality = static_cast<int>(a.get_int("quality", 80));
    info.set("image_width", w);
    info.set("image_height", h);
    std::string text = what + ": " + std::to_string(w) + "x" + std::to_string(h) + " image";
    if (w != shot.width) text += " (scaled from " + std::to_string(shot.width) + "x" + std::to_string(shot.height) + ")";
    const std::string save = a.get_string("save_to");
    if (!save.empty()) {
        // Full resolution to the file.
        std::string bytes, err;
        const std::string ext = save.size() > 4 ? save.substr(save.size() - 4) : "";
        const bool jpeg = ext == ".jpg" || ext == "jpeg";
        if (!image::encode(shot, jpeg ? "jpeg" : "png", quality, bytes, err)) throw ToolError(err);
        const fs::path p = fs::path(widen(save));
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
        FILE* f = _wfopen(p.c_str(), L"wb");
        if (!f) throw ToolError("Couldn't write " + save);
        fwrite(bytes.data(), 1, bytes.size(), f);
        fclose(f);
        text += "; saved full size to " + save;
        info.set("saved_to", save);
    }
    if (!a.get_bool("include_image", true)) return result_with(text, info);
    return image_tool_result(out, format, quality, text, info);
}

// ---------------------------------------------------------------------------------
// input
// ---------------------------------------------------------------------------------

void qmp(const std::string& cmd) {
    std::string resp, err;
    if (!qmp_execute(cmd, resp, err)) throw ToolError(err);
}

std::string abs_cmd(int ax, int ay) {
    return "{\"execute\":\"input-send-event\",\"arguments\":{\"device\":\"gfx\",\"head\":0,\"events\":["
           "{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":" + std::to_string(ax) + "}},"
           "{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":" + std::to_string(ay) + "}}]}}";
}

std::string btn_cmd(const std::string& button, bool down) {
    return std::string("{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[{\"type\":\"btn\",\"data\":{\"down\":") +
           (down ? "true" : "false") + ",\"button\":\"" + button + "\"}}]}}";
}

std::string keys_cmd(const std::vector<std::string>& qcodes, bool down) {
    std::vector<std::pair<std::string, bool>> ev;
    if (down) for (const auto& k : qcodes) ev.emplace_back(k, true);
    else for (auto it = qcodes.rbegin(); it != qcodes.rend(); ++it) ev.emplace_back(*it, false);
    return wsm::core::build_input_key_event_cmd(ev);
}

struct Point { int x, y; };   // QEMU absolute axis values

// x/y from the arguments, in screenshot (default) or screen coordinates, to QEMU's axis.
Point to_point(const Value& a, const char* kx, const char* ky) {
    if (!a.contains(kx) || !a.contains(ky)) throw ToolError(std::string(kx) + " and " + ky + " are required");
    int sw = 0, sh = 0;
    screen_size(sw, sh);
    double x = a.get_number(kx), y = a.get_number(ky);
    if (a.get_string("coordinates", "screenshot") == "screenshot") {
        std::lock_guard<std::mutex> l(g_frame_mu);
        if (g_frame.valid()) input::screenshot_to_screen(g_frame, x, y, x, y);
    }
    return {input::to_abs(x, sw), input::to_abs(y, sh)};
}

std::vector<std::string> modifier_codes(const Value& a) {
    std::vector<std::string> mods;
    for (const auto& m : a.get_strings("modifiers")) {
        std::vector<std::string> q;
        std::string err;
        if (!input::parse_combo(m, q, err)) throw ToolError("modifiers: " + err);
        for (auto& c : q) mods.push_back(c);
    }
    return mods;
}

void move_to(Point p, bool nudge) {
    if (nudge) {
        // A small step first: macOS then always sees a fresh hover at the target.
        qmp(abs_cmd(p.x >= 64 ? p.x - 64 : p.x + 64, p.y));
        Sleep(30);
    }
    qmp(abs_cmd(p.x, p.y));
}

void click(const std::string& button, int count) {
    for (int i = 0; i < count; ++i) {
        qmp(btn_cmd(button, true));
        Sleep(60);
        qmp(btn_cmd(button, false));
        if (i + 1 < count) Sleep(90);
    }
}

} // namespace

ToolResult image_tool_result(const image::Image& img, const std::string& format, int quality, const std::string& text,
                             Value structured) {
    std::string bytes, err;
    const bool jpeg = format == "jpeg" || format == "jpg";
    if (!image::encode(img, jpeg ? "jpeg" : "png", quality, bytes, err)) throw ToolError(err);
    ToolResult r = ToolResult::text(text);
    r.add_image(image::base64_encode(bytes), jpeg ? "image/jpeg" : "image/png");
    r.structured = std::move(structured);
    return r;
}

// Clicks the centre of a rectangle given in macOS points (accessibility positions).
void click_points(double x, double y, double w, double h, double screen_points_width, const std::string& button) {
    int sw = 0, sh = 0;
    screen_size(sw, sh);
    const double s = screen_points_width > 0 ? sw / screen_points_width : 1.0;
    const Point p{input::to_abs((x + w / 2) * s, sw), input::to_abs((y + h / 2) * s, sh)};
    move_to(p, true);
    Sleep(80);
    click(button, 1);
}

// =====================================================================================
// tools
// =====================================================================================

// The device's screen, scaled to device points by default so that x/y read off the image go
// straight to simulator action=tap/swipe (units=pixels keeps the native resolution).
ToolResult simulator_screenshot(const Value& a, CallContext& ctx) {
    ensure_runtime(&ctx);
    note_activity();
    const std::string dev = a.get_string("device", "booted");
    GuestOptions o;
    o.ctx = &ctx;
    o.timeout_s = 90;
    const std::string out = guest_ok("j=$(" + simulator_ui_command(obj({{"action", "info"}, {"device", dev}})) + ") || exit 1\n"
                                     "printf '%s\\n' \"$j\"\n"
                                     "u=$(printf %s \"$j\" | /usr/bin/python3 -c 'import json,sys; print(json.load(sys.stdin)[\"data\"][\"udid\"])')\n"
                                     "f=$(mktemp -t wsmsim).png\n"
                                     "xcrun simctl io \"$u\" screenshot --type=png \"$f\" >/dev/null || exit 1\n"
                                     "base64 < \"$f\"; rm -f \"$f\"", o);
    const auto nl = out.find('\n');
    Value info;
    if (nl == std::string::npos || !Value::parse(out.substr(0, nl), info)) throw ToolError("The simulator screenshot failed: " + clip(out, 500));
    const Value& d = info["data"];
    std::string bytes, err;
    image::base64_decode(out.substr(nl + 1), bytes);
    image::Image img;
    if (!image::decode(bytes, img, err)) throw ToolError("The simulator screenshot couldn't be read: " + err);
    const int pw = static_cast<int>(d["points"].size() == 2 ? d["points"].items()[0].as_number() : 0);
    const int ph = static_cast<int>(d["points"].size() == 2 ? d["points"].items()[1].as_number() : 0);
    Value opts = a;
    const bool points = a.get_string("units", "points") != "pixels" && pw > 0 && ph > 0;
    if (points && a["max_width"].is_null() && a["max_height"].is_null()) {
        opts.set("max_width", pw);
        opts.set("max_height", ph);
    }
    std::string what = "Simulator " + d.get_string("name") + " (" + d.get_string("udid") + ") screenshot";
    if (pw > 0) {
        what = what + "; the screen is " + std::to_string(pw) + "x" + std::to_string(ph) + " points";
        if (points && opts.get_int("max_width") == pw) what += ", so image x/y are points for simulator action=tap";
        else what += " (image coordinates x " + std::to_string(pw) + "/image width = points)";
    }
    return deliver(img, opts, what, obj({{"target", "simulator"}, {"device", d.get_string("udid")}, {"name", d.get_string("name")},
                                         {"width", img.width}, {"height", img.height}, {"points_width", pw}, {"points_height", ph},
                                         {"scale", d["scale"]}}));
}

static ToolResult tool_screenshot(const Value& a, CallContext& ctx) {
    ensure_runtime(&ctx);
    note_activity();
    const std::string target = a.get_string("target", "screen");
    if (target == "simulator") return simulator_screenshot(a, ctx);
    const image::Image full = capture_screen();
    int rx = 0, ry = 0, rw = full.width, rh = full.height;
    std::string what = "Screen";
    if (target == "window" || target == "app") {
        const Value snap = list_windows(false);
        const long long id = a.get_int("window_id", 0);
        const std::string app = a.get_string("app");
        const Value* found = nullptr;
        for (const auto& w : snap["windows"].items()) {
            if (id ? w.get_int("id") == id : matches_app(w, app)) { found = &w; break; }
        }
        if (!found) throw ToolError(id ? "No visible window with id " + std::to_string(id)
                                       : "No visible window of " + (app.empty() ? std::string("any app") : app) + " (use window action=list)");
        window_pixels(snap, *found, full.width, rx, ry, rw, rh);
        what = "Window " + std::to_string(found->get_int("id")) + " (" + found->get_string("app") +
               (found->get_string("title").empty() ? "" : ": " + found->get_string("title")) + ")";
    }
    const Value& reg = a["region"];
    if (reg.is_object()) {
        rx += static_cast<int>(reg.get_number("x"));
        ry += static_cast<int>(reg.get_number("y"));
        rw = static_cast<int>(reg.get_number("width", rw));
        rh = static_cast<int>(reg.get_number("height", rh));
        what += " region";
    }
    rx = std::clamp(rx, 0, full.width - 1);
    ry = std::clamp(ry, 0, full.height - 1);
    rw = std::clamp(rw, 1, full.width - rx);
    rh = std::clamp(rh, 1, full.height - ry);
    const image::Image shot = (rx == 0 && ry == 0 && rw == full.width && rh == full.height) ? full : image::crop(full, rx, ry, rw, rh);
    int iw = 0, ih = 0;
    image::fit(shot.width, shot.height, static_cast<int>(a.get_int("max_width", 1280)), static_cast<int>(a.get_int("max_height", 1280)), iw, ih);
    {
        std::lock_guard<std::mutex> l(g_frame_mu);
        g_frame = ShotFrame{full.width, full.height, rx, ry, rw, rh, iw, ih};
    }
    Value info = obj({{"target", target}, {"screen_width", full.width}, {"screen_height", full.height},
                      {"region", obj({{"x", rx}, {"y", ry}, {"width", rw}, {"height", rh}})}});
    ToolResult r = deliver(shot, a, what, info);
    std::string note = "\nmouse coordinates=screenshot (default) use this image's pixels (" + std::to_string(iw) + "x" +
                       std::to_string(ih) + "); coordinates=screen uses the full " + std::to_string(full.width) + "x" +
                       std::to_string(full.height) + " screen.";
    Value content = Value::array();
    for (size_t i = 0; i < r.content.size(); ++i) {
        Value c = r.content.at(i);
        if (i == 0 && c.get_string("type") == "text") c.set("text", c.get_string("text") + note);
        content.push(c);
    }
    r.content = content;
    return r;
}

static ToolResult tool_mouse(const Value& a, CallContext& ctx) {
    ensure_runtime(&ctx);
    note_activity();
    const std::string action = a.get_string("action", "click");
    std::string button = a.get_string("button", "left");
    if (button != "left" && button != "right" && button != "middle") throw ToolError("button must be left, right or middle");
    const auto mods = modifier_codes(a);
    if (!mods.empty()) { qmp(keys_cmd(mods, true)); Sleep(40); }
    struct Release {
        const std::vector<std::string>& m;
        ~Release() { if (!m.empty()) { try { Sleep(40); qmp(keys_cmd(m, false)); } catch (...) {} } }
    } release{mods};

    std::string done;
    if (action == "move") {
        move_to(to_point(a, "x", "y"), false);
        done = "Moved the pointer.";
    } else if (action == "click" || action == "double_click" || action == "triple_click" || action == "right_click" ||
               action == "middle_click") {
        if (a.contains("x")) { move_to(to_point(a, "x", "y"), true); Sleep(80); }
        if (action == "right_click") button = "right";
        if (action == "middle_click") button = "middle";
        const int count = action == "double_click" ? 2 : action == "triple_click" ? 3 : static_cast<int>(std::clamp<long long>(a.get_int("clicks", 1), 1, 5));
        click(button, count);
        done = "Clicked (" + button + (count > 1 ? " x" + std::to_string(count) : "") + ").";
    } else if (action == "down" || action == "up") {
        if (a.contains("x")) move_to(to_point(a, "x", "y"), action == "down");
        qmp(btn_cmd(button, action == "down"));
        done = "Button " + button + " " + action + ".";
    } else if (action == "drag") {
        const Point from = to_point(a, "x", "y"), to = to_point(a, "to_x", "to_y");
        const int steps = static_cast<int>(std::clamp<long long>(a.get_int("steps", 20), 2, 200));
        const int ms = static_cast<int>(std::clamp<long long>(a.get_int("duration_ms", 400), 50, 10000));
        move_to(from, true);
        Sleep(80);
        qmp(btn_cmd(button, true));
        Sleep(120);
        for (int i = 1; i <= steps; ++i) {
            qmp(abs_cmd(from.x + (to.x - from.x) * i / steps, from.y + (to.y - from.y) * i / steps));
            Sleep(static_cast<DWORD>(ms / steps));
        }
        Sleep(120);
        qmp(btn_cmd(button, false));
        done = "Dragged.";
    } else if (action == "scroll") {
        if (a.contains("x")) { move_to(to_point(a, "x", "y"), false); Sleep(50); }
        const long long dy = a.get_int("scroll_y", 0), dx = a.get_int("scroll_x", 0);
        if (dy == 0 && dx == 0) throw ToolError("scroll_y (positive: down) or scroll_x (positive: right) is required");
        auto wheel = [](const std::string& b, long long n) {
            for (long long i = 0; i < std::min<long long>(n, 200); ++i) {
                qmp(btn_cmd(b, true));
                qmp(btn_cmd(b, false));
                Sleep(15);
            }
        };
        if (dy) wheel(dy > 0 ? "wheel-down" : "wheel-up", dy > 0 ? dy : -dy);
        if (dx) wheel(dx > 0 ? "wheel-right" : "wheel-left", dx > 0 ? dx : -dx);
        done = "Scrolled.";
    } else {
        throw ToolError("Unknown action: " + action);
    }
    if (a.get_bool("screenshot_after")) {
        Sleep(static_cast<DWORD>(std::clamp<long long>(a.get_int("settle_ms", 500), 0, 10000)));
        Value s = obj({{"target", "screen"}});
        for (const char* k : {"max_width", "max_height", "format", "quality"}) if (a.contains(k)) s.set(k, a[k]);
        ToolResult shot = tool_screenshot(s, ctx);
        ToolResult r = ToolResult::text(done);
        for (const auto& c : shot.content.items()) r.content.push(c);
        r.structured = shot.structured;
        return r;
    }
    return ToolResult::text(done);
}

static ToolResult tool_keyboard(const Value& a, CallContext& ctx) {
    ensure_runtime(&ctx);
    note_activity();
    wsm::core::QmpUnixClient qmp_client;
    std::string done;
    const std::string text = a.get_string("text");
    if (!text.empty()) {
        std::string method = a.get_string("method", "auto");
        if (method == "auto") method = input::typeable(text) && text.size() <= 400 ? "keys" : "paste";
        if (method == "keys") {
            if (!input::typeable(text))
                throw ToolError("Some characters can't be typed as US-layout keys; use method=paste");
            const int hold = static_cast<int>(std::clamp<long long>(a.get_int("key_delay_ms", 12), 5, 200));
            if (!qmp_client.type_ascii_text(text, hold, hold)) throw ToolError("Typing failed (QEMU monitor busy or the runtime isn't running)");
            done += "Typed " + std::to_string(text.size()) + " characters. ";
        } else if (method == "paste") {
            GuestOptions o;
            o.ctx = &ctx;
            o.stdin_data = text;
            guest_ok("pbcopy", o);
            std::vector<std::string> q;
            std::string err;
            input::parse_combo("cmd+v", q, err);
            Sleep(100);
            if (!qmp_client.send_key_combo(q, 40)) throw ToolError("Pasting failed");
            done += "Pasted " + std::to_string(text.size()) + " characters (via the clipboard). ";
        } else {
            throw ToolError("method must be auto, keys or paste");
        }
    }
    std::vector<std::string> combos = a.get_strings("keys");
    const long long repeat = std::clamp<long long>(a.get_int("repeat", 1), 1, 500);
    const DWORD delay = static_cast<DWORD>(std::clamp<long long>(a.get_int("delay_ms", 60), 0, 10000));
    if (!combos.empty()) {
        std::vector<std::vector<std::string>> parsed;
        for (const auto& c : combos) {
            std::vector<std::string> q;
            std::string err;
            if (!input::parse_combo(c, q, err)) throw ToolError("keys: " + err + " (in '" + c + "')");
            parsed.push_back(q);
        }
        const DWORD hold = static_cast<DWORD>(std::clamp<long long>(a.get_int("hold_ms", 40), 10, 5000));
        for (long long r = 0; r < repeat; ++r) {
            for (const auto& q : parsed) {
                if (ctx.is_cancelled()) throw ToolError("Cancelled");
                if (!qmp_client.send_key_combo(q, hold)) throw ToolError("Sending keys failed (QEMU monitor busy or the runtime isn't running)");
                if (delay) Sleep(delay);
            }
        }
        std::string list;
        for (const auto& c : combos) list += (list.empty() ? "" : ", ") + c;
        done += "Pressed " + list + (repeat > 1 ? " x" + std::to_string(repeat) : "") + ".";
    }
    if (done.empty()) throw ToolError("Give text to type and/or keys to press");
    if (a.get_bool("screenshot_after")) {
        Sleep(static_cast<DWORD>(std::clamp<long long>(a.get_int("settle_ms", 500), 0, 10000)));
        ToolResult shot = tool_screenshot(obj({{"target", "screen"}}), ctx);
        ToolResult r = ToolResult::text(trim(done));
        for (const auto& c : shot.content.items()) r.content.push(c);
        return r;
    }
    return ToolResult::text(trim(done));
}

// ---------------------------------------------------------------------------------
// accessibility (System Events)
// ---------------------------------------------------------------------------------

static const char* kUiJxa = R"JXA(
function run(argv) {
  const a = JSON.parse(argv[0] || '{}');
  const se = Application('System Events');
  const out = (o) => JSON.stringify(o);
  let proc;
  try {
    if (a.pid) proc = se.processes.whose({ unixId: a.pid })[0];
    else if (a.bundle_id) proc = se.processes.whose({ bundleIdentifier: a.bundle_id })[0];
    else if (a.app) proc = se.processes.byName(a.app);
    else proc = se.processes.whose({ frontmost: true })[0];
    proc.name();
  } catch (e) {
    const m = String(e.message || e);
    if (/assistive|not allowed|-25211|-1719|-1743/i.test(m)) return out({ error: 'ACCESS: ' + m });
    return out({ error: 'App not found or not running: ' + (a.bundle_id || a.app || a.pid || 'frontmost app') + ' (' + m + ')' });
  }
  const str = (v) => { if (v === null || v === undefined) return undefined; try { const s = String(v); return s.length > 300 ? s.slice(0, 300) + '...' : s; } catch (e) { return undefined; } };
  function info(el, path) {
    let p = {};
    try { p = el.properties(); } catch (e) { return { path: path, error: String(e.message || e) }; }
    const n = { path: path, role: p.role, subrole: p.subrole || undefined, title: str(p.title) || undefined, name: str(p.name) || undefined,
                description: str(p.description) || undefined, value: str(p.value), enabled: p.enabled, focused: p.focused || undefined,
                selected: p.selected || undefined };
    if (p.position) { n.x = p.position[0]; n.y = p.position[1]; }
    if (p.size) { n.width = p.size[0]; n.height = p.size[1]; }
    return n;
  }
  function roots() {
    const r = [];
    let wins = [];
    try { wins = proc.windows(); } catch (e) {}
    for (let i = 0; i < wins.length; i++) r.push({ el: wins[i], path: 'w' + i });
    if (a.include_menu) r.push({ el: proc.menuBars[0], path: 'm' });
    return r;
  }
  function resolve(path) {
    const parts = String(path).split('/');
    let el;
    if (parts[0] === 'm') el = proc.menuBars[0];
    else if (parts[0][0] === 'w') el = proc.windows[parseInt(parts[0].slice(1), 10)];
    else throw new Error('Paths start with w<index> (a window) or m (the menu bar): ' + path);
    for (const s of parts.slice(1)) el = el.uiElements[parseInt(s, 10)];
    return el;
  }
  let budget = a.max_nodes || 400;
  function tree(el, path, depth) {
    if (budget-- <= 0) return { path: path, truncated: true };
    const n = info(el, path);
    if (depth > 0) {
      let kids = [];
      try { kids = el.uiElements(); } catch (e) {}
      if (kids.length) {
        n.children = [];
        for (let i = 0; i < kids.length && budget > 0; i++) n.children.push(tree(kids[i], path + '/' + i, depth - 1));
        if (kids.length > n.children.length) n.more_children = kids.length - n.children.length;
      }
    }
    return n;
  }
  const lc = (s) => String(s || '').toLowerCase();
  function matches(n) {
    if (a.role && lc(n.role) !== lc(a.role) && lc(n.role) !== 'ax' + lc(a.role) && lc(n.subrole) !== lc(a.role)) return false;
    if (a.text) {
      const t = lc(a.text);
      if (![n.title, n.name, n.description, n.value].some((v) => lc(v).includes(t))) return false;
    }
    return true;
  }
  try {
    const procName = proc.name();
    const procInfo = { app: procName, pid: proc.unixId(), bundle_id: (() => { try { return proc.bundleIdentifier(); } catch (e) { return ''; } })() };
    if (a.action === 'tree') {
      const depth = a.depth || 4;
      if (a.path) return out(Object.assign(procInfo, { tree: [tree(resolve(a.path), a.path, depth)] }));
      return out(Object.assign(procInfo, { tree: roots().map((r) => tree(r.el, r.path, depth)) }));
    }
    if (a.action === 'find') {
      const results = [];
      const limit = a.max_results || 50;
      budget = a.max_nodes || 3000;
      const maxDepth = a.depth || 12;
      const walk = (el, path, depth) => {
        if (results.length >= limit || budget-- <= 0) return;
        const n = info(el, path);
        if (matches(n)) results.push(n);
        if (depth <= 0) return;
        let kids = [];
        try { kids = el.uiElements(); } catch (e) {}
        for (let i = 0; i < kids.length && results.length < limit; i++) walk(kids[i], path + '/' + i, depth - 1);
      };
      const start = a.path ? [{ el: resolve(a.path), path: a.path }] : roots();
      for (const r of start) walk(r.el, r.path, maxDepth);
      return out(Object.assign(procInfo, { results: results, searched_all: budget > 0 }));
    }
    if (a.action === 'menu') {
      const names = String(a.menu_path).split('>').map((s) => s.trim()).filter((s) => s.length);
      if (names.length < 2) return out({ error: 'menu_path needs a menu and an item, like "File > Save"' });
      let item = proc.menuBars[0].menuBarItems.byName(names[0]);
      for (let i = 1; i < names.length; i++) item = item.menus[0].menuItems.byName(names[i]);
      item.click();
      return out(Object.assign(procInfo, { done: 'Chose ' + names.join(' > ') }));
    }
    if (a.action === 'activate') {
      proc.frontmost = true;
      return out(Object.assign(procInfo, { done: 'Brought to the front' }));
    }
    if (!a.path) return out({ error: 'path is required (from tree or find)' });
    const el = resolve(a.path);
    if (a.action === 'get') {
      const n = info(el, a.path);
      try { n.actions = el.actions().map((x) => x.name()); } catch (e) {}
      try { n.attributes = el.attributes().map((x) => x.name()); } catch (e) {}
      return out(Object.assign(procInfo, { element: n }));
    }
    if (a.action === 'press' || a.action === 'perform') {
      const name = a.action === 'press' ? 'AXPress' : a.ax_action;
      try { el.actions.byName(name).perform(); }
      catch (e) { if (a.action === 'press') el.click(); else throw e; }
      return out(Object.assign(procInfo, { done: (name || 'press') + ' on ' + a.path }));
    }
    if (a.action === 'set_value') { el.value = a.value; return out(Object.assign(procInfo, { done: 'Value set', element: info(el, a.path) })); }
    if (a.action === 'focus') { el.focused = true; return out(Object.assign(procInfo, { done: 'Focused' })); }
    if (a.action === 'locate') { return out(Object.assign(procInfo, { element: info(el, a.path) })); }
    if (a.action === 'window') {
      const w = proc.windows[parseInt(String(a.path).slice(1), 10)];
      if (a.x !== undefined && a.y !== undefined) w.position = [a.x, a.y];
      if (a.width !== undefined && a.height !== undefined) w.size = [a.width, a.height];
      if (a.minimize) w.attributes.byName('AXMinimized').value = true;
      if (a.close) { w.buttons.whose({ subrole: 'AXCloseButton' })[0].click(); return out(Object.assign(procInfo, { done: 'Closed' })); }
      if (a.raise) w.actions.byName('AXRaise').perform();
      return out(Object.assign(procInfo, { element: info(w, a.path) }));
    }
    return out({ error: 'Unknown action: ' + a.action });
  } catch (e) {
    const m = String(e.message || e);
    if (/assistive|not allowed|-25211|-1719|-1743/i.test(m)) return out({ error: 'ACCESS: ' + m });
    return out({ error: m });
  }
}
)JXA";

static Value ui_call(Value args, double timeout_s) {
    try {
        return jxa_json(kUiJxa, args, timeout_s);
    } catch (const ToolError& e) {
        const std::string m = e.what();
        if (m.rfind("ACCESS: ", 0) == 0 || m.find("assistive") != std::string::npos || m.find("-1743") != std::string::npos)
            throw ToolError("macOS hasn't allowed SSH sessions to use accessibility (UI scripting): " + m.substr(m.rfind("ACCESS: ", 0) == 0 ? 8 : 0) +
                            "\nUse screenshot + mouse/keyboard instead (they need no permission), or allow it once: "
                            "System Settings > Privacy & Security > Accessibility, then add and enable "
                            "/usr/libexec/sshd-keygen-wrapper (and Automation for System Events if asked). "
                            "The screenshot, mouse and keyboard tools can do this.");
        throw;
    }
}

static void render_node(const Value& n, int depth, std::string& out) {
    out += std::string(static_cast<size_t>(depth) * 2, ' ') + n.get_string("path") + " " + n.get_string("role");
    if (!n.get_string("subrole").empty()) out += "/" + n.get_string("subrole");
    for (const char* k : {"title", "name", "description"}) {
        const std::string v = n.get_string(k);
        if (!v.empty()) { out += std::string(" ") + k + "=\"" + v + "\""; }
    }
    if (n.contains("value") && !n.get_string("value").empty()) out += " value=\"" + n.get_string("value") + "\"";
    if (n.contains("x"))
        out += " [" + std::to_string(n.get_int("x")) + "," + std::to_string(n.get_int("y")) + " " + std::to_string(n.get_int("width")) +
               "x" + std::to_string(n.get_int("height")) + "]";
    if (n.contains("enabled") && !n.get_bool("enabled", true)) out += " disabled";
    if (n.get_bool("focused")) out += " focused";
    if (n.get_bool("selected")) out += " selected";
    if (n.get_bool("truncated")) out += " ...";
    out += "\n";
    for (const auto& c : n["children"].items()) render_node(c, depth + 1, out);
    if (n.get_int("more_children")) out += std::string(static_cast<size_t>(depth + 1) * 2, ' ') + "... " + std::to_string(n.get_int("more_children")) + " more\n";
}

static ToolResult tool_ui(const Value& a, CallContext& ctx) {
    ensure_runtime(&ctx);
    const std::string action = a.get_string("action", "tree");
    Value args = Value::object();
    for (const char* k : {"action", "app", "bundle_id", "pid", "path", "depth", "max_nodes", "max_results", "role", "text",
                          "menu_path", "value", "ax_action", "include_menu", "x", "y", "width", "height", "minimize", "close", "raise"})
        if (a.contains(k)) args.set(k, a[k]);
    if (action == "click") {
        // The element's centre, clicked with the real mouse (for elements without AXPress).
        args.set("action", "locate");
        Value r = ui_call(args, 60);
        const Value& e = r["element"];
        if (!e.contains("x")) throw ToolError("The element has no position");
        const Value snap = list_windows(false);
        click_points(e.get_number("x"), e.get_number("y"), e.get_number("width"), e.get_number("height"),
                     snap["screen"].get_number("width"), a.get_string("button", "left"));
        return ToolResult::text("Clicked " + e.get_string("role") + " " + a.get_string("path") + " at its centre.");
    }
    const Value r = ui_call(args, std::clamp<double>(a.get_number("timeout_s", 90), 5, 600));
    std::string text = r.get_string("app") + " (pid " + std::to_string(r.get_int("pid")) + ")\n";
    if (action == "tree") {
        for (const auto& n : r["tree"].items()) render_node(n, 0, text);
        if (r["tree"].size() == 0) text += "(no windows)\n";
        text += "Use path with action=press/set_value/focus/get/click, e.g. path=\"w0/3/1\".";
    } else if (action == "find") {
        for (const auto& n : r["results"].items()) render_node(n, 0, text);
        if (r["results"].size() == 0) text += "No matching elements.\n";
    } else if (r.contains("element")) {
        render_node(r["element"], 0, text);
        if (r["element"].contains("actions")) text += "actions: " + r["element"]["actions"].dump() + "\n";
        if (r.contains("done")) text = r.get_string("done") + "\n" + text;
    } else {
        text += r.get_string("done");
    }
    Value structured = r;
    return result_with(text, structured);
}

// ---------------------------------------------------------------------------------
// windows, apps, clipboard
// ---------------------------------------------------------------------------------

static const char* kAppsJxa = R"JXA(
ObjC.import('AppKit');
function run(argv) {
  const a = JSON.parse(argv[0] || '{}');
  const ws = $.NSWorkspace.sharedWorkspace;
  const list = ws.runningApplications.js.map((app) => ({
    name: ObjC.unwrap(app.localizedName) || '', bundle_id: ObjC.unwrap(app.bundleIdentifier) || '', pid: app.processIdentifier,
    active: !!app.active, hidden: !!app.hidden, regular: app.activationPolicy === 0,
    path: app.bundleURL.isNil() ? '' : ObjC.unwrap(app.bundleURL.path), _app: app }));
  const pick = () => list.filter((x) => (a.pid && x.pid === a.pid) || (a.bundle_id && x.bundle_id.toLowerCase() === String(a.bundle_id).toLowerCase()) ||
                                        (a.app && (x.name.toLowerCase() === String(a.app).toLowerCase() || x.bundle_id.toLowerCase() === String(a.app).toLowerCase())));
  const clean = (x) => { const c = Object.assign({}, x); delete c._app; return c; };
  if (a.action === 'running') return JSON.stringify({ apps: list.filter((x) => a.all || x.regular).map(clean) });
  if (a.action === 'find') return JSON.stringify({ apps: pick().map(clean) });
  if (a.action === 'quit' || a.action === 'activate' || a.action === 'hide' || a.action === 'unhide') {
    const hits = pick();
    if (!hits.length) return JSON.stringify({ error: 'Not running: ' + (a.bundle_id || a.app || a.pid) });
    for (const h of hits) {
      if (a.action === 'quit') { if (a.force) h._app.forceTerminate; else h._app.terminate; }
      if (a.action === 'activate') { h._app.unhide; h._app.activateWithOptions(3); }
      if (a.action === 'hide') h._app.hide;
      if (a.action === 'unhide') h._app.unhide;
    }
    if (a.action === 'quit') {
      for (let i = 0; i < (a.wait || 10) * 4; i++) {
        if (hits.every((h) => h._app.terminated)) break;
        delay(0.25);
      }
      return JSON.stringify({ apps: hits.map(clean), terminated: hits.every((h) => h._app.terminated) });
    }
    return JSON.stringify({ apps: hits.map(clean) });
  }
  return JSON.stringify({ error: 'Unknown action' });
}
)JXA";

static ToolResult tool_window(const Value& a, CallContext& ctx) {
    ensure_runtime(&ctx);
    const std::string action = a.get_string("action", "list");
    if (action == "list") {
        const Value snap = list_windows(a.get_bool("all"));
        const std::string app = a.get_string("app");
        int sw = 0, sh = 0;
        screen_size(sw, sh);
        const double s = snap["screen"].get_number("width") > 0 ? sw / snap["screen"].get_number("width") : 1.0;
        std::string text = "Screen " + std::to_string(sw) + "x" + std::to_string(sh) + " pixels (" +
                           std::to_string(snap["screen"].get_int("width")) + "x" + std::to_string(snap["screen"].get_int("height")) +
                           " points). Windows, front to back (bounds in screen pixels):\n";
        Value list = Value::array();
        for (const auto& w : snap["windows"].items()) {
            if (!matches_app(w, app)) continue;
            Value e = w;
            e.set("pixel_x", static_cast<int>(w.get_number("x") * s));
            e.set("pixel_y", static_cast<int>(w.get_number("y") * s));
            e.set("pixel_width", static_cast<int>(w.get_number("width") * s));
            e.set("pixel_height", static_cast<int>(w.get_number("height") * s));
            list.push(e);
            text += "  id " + std::to_string(w.get_int("id")) + "  " + w.get_string("app") + " [" + w.get_string("bundle_id") + ", pid " +
                    std::to_string(w.get_int("pid")) + "] \"" + w.get_string("title") + "\" at " + std::to_string(e.get_int("pixel_x")) +
                    "," + std::to_string(e.get_int("pixel_y")) + " " + std::to_string(e.get_int("pixel_width")) + "x" +
                    std::to_string(e.get_int("pixel_height")) + (w.get_int("layer") ? " layer " + std::to_string(w.get_int("layer")) : "") + "\n";
        }
        if (list.size() == 0) text += "  (none)\n";
        return result_with(text, obj({{"screen_width", sw}, {"screen_height", sh}, {"windows", list}}));
    }
    if (action == "activate" || action == "hide" || action == "unhide") {
        Value args = obj({{"action", action}});
        for (const char* k : {"app", "bundle_id", "pid"}) if (a.contains(k)) args.set(k, a[k]);
        jxa_json(kAppsJxa, args, 30);
        return ToolResult::text("Done: " + action + ".");
    }
    if (action == "move" || action == "resize" || action == "minimize" || action == "close" || action == "raise") {
        Value args = obj({{"action", "window"}, {"path", "w" + std::to_string(a.get_int("index", 0))}});
        for (const char* k : {"app", "bundle_id", "pid", "x", "y", "width", "height"}) if (a.contains(k)) args.set(k, a[k]);
        if (action == "minimize") args.set("minimize", true);
        if (action == "close") args.set("close", true);
        if (action == "raise") args.set("raise", true);
        const Value r = ui_call(args, 60);
        return ToolResult::text(r.contains("done") ? r.get_string("done") : "Window " + action + " done: " + json_text(r["element"]));
    }
    throw ToolError("Unknown action: " + action);
}

static ToolResult tool_app(const Value& a, CallContext& ctx) {
    ensure_runtime(&ctx);
    note_activity();
    const std::string action = a.get_string("action", "running");
    if (action == "running") {
        const Value r = jxa_json(kAppsJxa, obj({{"action", "running"}, {"all", a.get_bool("all")}}), 30);
        std::string text;
        for (const auto& x : r["apps"].items())
            text += x.get_string("name") + "  [" + x.get_string("bundle_id") + "] pid " + std::to_string(x.get_int("pid")) +
                    (x.get_bool("active") ? " (frontmost)" : "") + (x.get_bool("hidden") ? " (hidden)" : "") + "\n";
        return result_with(text.empty() ? "No apps running." : text, r);
    }
    if (action == "installed") {
        const std::string script =
            "for d in /Applications /Applications/Utilities /System/Applications /System/Applications/Utilities \"$HOME/Applications\" "
            "/Applications/Xcode.app/Contents/Developer/Applications; do\n"
            "  for app in \"$d\"/*.app; do [ -d \"$app\" ] || continue\n"
            "    id=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' \"$app/Contents/Info.plist\" 2>/dev/null)\n"
            "    v=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' \"$app/Contents/Info.plist\" 2>/dev/null)\n"
            "    printf '%s\\t%s\\t%s\\n' \"$app\" \"$id\" \"$v\"\n"
            "  done\n"
            "done\n";
        GuestOptions o;
        o.ctx = &ctx;
        o.timeout_s = 120;
        const std::string out = guest_ok(script, o);
        Value list = Value::array();
        std::string text;
        const std::string filter = a.get_string("app");
        for (const auto& line : split_lines(out)) {
            const auto t1 = line.find('\t'), t2 = line.find('\t', t1 + 1);
            if (t1 == std::string::npos || t2 == std::string::npos) continue;
            const std::string path = line.substr(0, t1), id = line.substr(t1 + 1, t2 - t1 - 1), ver = line.substr(t2 + 1);
            if (!filter.empty() && path.find(filter) == std::string::npos && id.find(filter) == std::string::npos) continue;
            list.push(obj({{"path", path}, {"bundle_id", id}, {"version", ver}}));
            text += path + "  [" + id + "] " + ver + "\n";
        }
        return result_with(text.empty() ? "No apps found." : text, obj({{"apps", list}}));
    }
    if (action == "library") {
        auto r = wsm::daemon::get("/api/apps", 30000);
        Value v;
        Value::parse(r.body, v);
        return result_with(json_text(v), v);
    }
    if (action == "launch" || action == "open") {
        std::string cmd = "open";
        const std::string bundle = a.get_string("bundle_id");
        const std::string app = a.get_string("app");
        if (!bundle.empty()) cmd += " -b " + q(bundle);
        else if (!app.empty()) cmd += " -a " + (app.find('/') != std::string::npos || app.find('\\') != std::string::npos ? gpath(app) : q(app));
        if (a.get_bool("new_instance")) cmd += " -n";
        if (a.get_bool("background")) cmd += " -g";
        if (a.get_bool("hidden")) cmd += " -j";
        if (a.get_bool("fresh")) cmd += " -F";
        const Value& env = a["env"];
        for (size_t i = 0; env.is_object() && i < env.keys().size(); ++i) cmd += " --env " + q(env.keys()[i] + "=" + env.value_at(i).as_string());
        const std::string path = a.get_string("path");
        const std::string url = a.get_string("url");
        if (!path.empty()) cmd += " " + gpath(path);
        if (!url.empty()) cmd += " " + q(url);
        if (bundle.empty() && app.empty() && path.empty() && url.empty()) throw ToolError("Give bundle_id, app, path or url");
        const auto args = a.get_strings("args");
        if (!args.empty()) { cmd += " --args"; for (const auto& x : args) cmd += " " + q(x); }
        GuestOptions o;
        o.ctx = &ctx;
        o.timeout_s = 120;
        guest_ok(cmd, o);
        std::string text = "Opened " + (bundle.empty() ? (app.empty() ? (path.empty() ? url : path) : app) : bundle) + ".";
        const double wait = std::clamp<double>(a.get_number("wait_s", 15), 0, 600);
        const std::string who = bundle.empty() ? app : bundle;
        if (wait > 0 && !who.empty()) {
            const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(wait * 1000);
            std::string win;
            while (GetTickCount64() < deadline && !ctx.is_cancelled()) {
                const Value snap = list_windows(false);
                for (const auto& w : snap["windows"].items())
                    if (matches_app(w, who) || (app.find(".app") != std::string::npos && app.find(w.get_string("app")) != std::string::npos)) {
                        win = "window id " + std::to_string(w.get_int("id")) + " \"" + w.get_string("title") + "\" (pid " + std::to_string(w.get_int("pid")) + ")";
                        break;
                    }
                if (!win.empty()) break;
                Sleep(1000);
            }
            text += win.empty() ? " No window appeared within " + std::to_string(static_cast<int>(wait)) + " s (it may still be starting, or have no window)."
                                : " It shows " + win + ".";
        }
        return ToolResult::text(text);
    }
    if (action == "quit" || action == "activate" || action == "hide") {
        Value args = obj({{"action", action}, {"force", a.get_bool("force")}});
        for (const char* k : {"app", "bundle_id", "pid"}) if (a.contains(k)) args.set(k, a[k]);
        const Value r = jxa_json(kAppsJxa, args, 60);
        std::string names;
        for (const auto& x : r["apps"].items()) names += (names.empty() ? "" : ", ") + x.get_string("name") + " (pid " + std::to_string(x.get_int("pid")) + ")";
        if (action == "quit")
            return ToolResult::text((r.get_bool("terminated") ? "Quit " : "Asked to quit (still running: try force=true) ") + names);
        return ToolResult::text("Done: " + action + " " + names);
    }
    if (action == "install") {
        const std::string src = a.get_string("path");
        if (src.empty()) throw ToolError("path (a .dmg, .pkg, .zip, .app or .xip, in macOS or on Windows) is required");
        const std::string dest = a.get_string("destination", "/Applications");
        const std::string script =
            "src=" + gpath(src) + "; dest=" + gpath(dest) + "\n"
            "[ -e \"$src\" ] || { echo \"No such file: $src\" >&2; exit 2; }\n"
            "put() { sudo -n rm -rf \"$dest/$(basename \"$1\")\"; sudo -n ditto \"$1\" \"$dest/$(basename \"$1\")\" && "
            "sudo -n xattr -dr com.apple.quarantine \"$dest/$(basename \"$1\")\" 2>/dev/null; echo \"installed $dest/$(basename \"$1\")\"; }\n"
            "case \"$src\" in\n"
            "  *.dmg|*.DMG) mnt=$(mktemp -d /tmp/wsmdmg.XXXXXX)\n"
            "    yes | hdiutil attach -nobrowse -noverify -noautoopen -mountpoint \"$mnt\" \"$src\" >/dev/null || exit 1\n"
            "    app=$(find \"$mnt\" -maxdepth 2 -name '*.app' -print | head -n1); pkg=$(find \"$mnt\" -maxdepth 2 -name '*.pkg' -print | head -n1); r=0\n"
            "    if [ -n \"$app\" ]; then put \"$app\" || r=1; elif [ -n \"$pkg\" ]; then sudo -n installer -pkg \"$pkg\" -target / || r=1; "
            "else echo 'The disk image has no .app or .pkg' >&2; r=1; fi\n"
            "    hdiutil detach \"$mnt\" -quiet || hdiutil detach \"$mnt\" -force -quiet; rmdir \"$mnt\" 2>/dev/null; exit $r;;\n"
            "  *.pkg|*.mpkg) sudo -n installer -pkg \"$src\" -target / ;;\n"
            "  *.zip) t=$(mktemp -d); ditto -x -k \"$src\" \"$t\" || exit 1; app=$(find \"$t\" -maxdepth 3 -name '*.app' -print | head -n1)\n"
            "    [ -n \"$app\" ] || { echo 'The zip has no .app' >&2; exit 1; }; put \"$app\"; rm -rf \"$t\";;\n"
            "  *.xip) cd \"$dest\" && sudo -n xip --expand \"$src\" && echo \"expanded into $dest\";;\n"
            "  *.app|*.app/) put \"${src%/}\";;\n"
            "  *) echo 'Unsupported file type (dmg, pkg, zip, xip, app)' >&2; exit 2;;\n"
            "esac\n";
        GuestOptions o;
        o.ctx = &ctx;
        o.progress = true;
        o.timeout_s = std::clamp<double>(a.get_number("timeout_s", 3600), 30, 4 * 3600);
        const ProcResult r = guest(script, o);
        return process_result(r, 20000);
    }
    if (action == "info") {
        std::string target = a.get_string("path");
        std::string script;
        if (target.empty()) {
            const std::string id = a.get_string("bundle_id");
            if (id.empty()) throw ToolError("path or bundle_id is required");
            for (char c : id)
                if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '-' && c != '_') throw ToolError("Invalid bundle id: " + id);
            script = "p=$(osascript -l JavaScript -e \"ObjC.import('AppKit'); const u = $.NSWorkspace.sharedWorkspace."
                     "URLForApplicationWithBundleIdentifier('" + id + "'); u.isNil() ? '' : u.path.js\")\n"
                     "[ -n \"$p\" ] || { echo 'No app with bundle id " + id + "' >&2; exit 2; }\n";
        } else {
            script = "p=" + gpath(target) + "\n";
        }
        script +=
            "pl=\"$p/Contents/Info.plist\"; [ -f \"$pl\" ] || pl=\"$p/Info.plist\"\n"
            "echo \"path: $p\"\n"
            "for k in CFBundleIdentifier CFBundleName CFBundleShortVersionString CFBundleVersion CFBundleExecutable LSMinimumSystemVersion "
            "MinimumOSVersion DTPlatformName DTSDKName DTXcode; do v=$(/usr/libexec/PlistBuddy -c \"Print :$k\" \"$pl\" 2>/dev/null) && echo \"$k: $v\"; done\n"
            "echo '--- signature ---'; codesign -dvv \"$p\" 2>&1 | grep -E 'Identifier|Authority|TeamIdentifier|Signature|flags' | head -n 12\n"
            "echo '--- entitlements ---'; codesign -d --entitlements - --xml \"$p\" 2>/dev/null | plutil -convert xml1 -o - - 2>/dev/null | head -c 6000\n"
            "echo '--- architectures ---'; e=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' \"$pl\" 2>/dev/null); "
            "{ [ -f \"$p/Contents/MacOS/$e\" ] && lipo -archs \"$p/Contents/MacOS/$e\"; } || { [ -f \"$p/$e\" ] && lipo -archs \"$p/$e\"; }\n";
        GuestOptions o;
        o.ctx = &ctx;
        o.timeout_s = 60;
        return ToolResult::text(trim(guest_ok(script, o)));
    }
    throw ToolError("Unknown action: " + action);
}

static ToolResult tool_clipboard(const Value& a, CallContext& ctx) {
    const std::string action = a.get_string("action", "get");
    GuestOptions o;
    o.ctx = &ctx;
    if (action == "get") {
        const std::string t = guest_ok("pbpaste", o);
        return ToolResult::text(t.empty() ? "(the clipboard has no text)" : json::sanitize_utf8(t));
    }
    if (action == "set") {
        o.stdin_data = a.get_string("text");
        guest_ok("pbcopy", o);
        return ToolResult::text("Copied " + std::to_string(o.stdin_data.size()) + " bytes to the macOS clipboard.");
    }
    throw ToolError("action must be get or set");
}

// =====================================================================================

void register_gui_tools(Server& s) {
    s.add({"screenshot", "Screenshot",
           "Capture the macOS screen (from the VM's display, so it works everywhere: login window, setup screens, "
           "any app), a window (window_id from window list) or an app's front window (app = name or bundle id), a "
           "region, or an iOS Simulator device's screen (target=simulator). Scaled to max_width/max_height (default "
           "1280). After a screen/window screenshot, mouse coordinates refer to this image's pixels by default. "
           "target=simulator returns the device screen in points (e.g. 402x874), the coordinates simulator "
           "action=tap/swipe take; units=pixels keeps the native resolution.",
           Schema()
               .str("target", "screen (default), window, app or simulator", false, {"screen", "window", "app", "simulator"})
               .integer("window_id", "target=window: the window id")
               .str("app", "target=app: app name or bundle id")
               .str("device", "target=simulator: device UDID or name (default: booted)")
               .str("units", "target=simulator: points (default: image sized to the screen in points) or pixels", false, {"points", "pixels"})
               .object("region", "Crop to {x, y, width, height} in screen pixels (relative to the window for window/app)",
                       obj({{"x", obj({{"type", "number"}})}, {"y", obj({{"type", "number"}})},
                            {"width", obj({{"type", "number"}})}, {"height", obj({{"type", "number"}})}}))
               .integer("max_width", "Largest width returned (default 1280; 0: full size)")
               .integer("max_height", "Largest height returned (default 1280; 0: full size)")
               .str("format", "png (default) or jpeg", false, {"png", "jpeg"})
               .integer("quality", "JPEG quality 1-100 (default 80)")
               .str("save_to", "Also save the full-size image to this Windows path (.png or .jpg)")
               .boolean("include_image", "Return the image (default true)"),
           annotations(true, false, false, false), tool_screenshot});

    s.add({"mouse", "Mouse",
           "Move, click, drag and scroll in macOS with a virtual mouse (works on anything on screen, no permissions "
           "needed). Coordinates are pixels of the latest screenshot by default (coordinates=screenshot), or of the "
           "full screen (coordinates=screen). modifiers holds keys during the action, e.g. [\"cmd\"] or [\"shift\"]. "
           "screenshot_after returns a new screenshot when done.",
           Schema()
               .str("action", "What to do", true, {"click", "double_click", "triple_click", "right_click", "middle_click", "move", "down", "up", "drag", "scroll"})
               .number("x", "X coordinate (optional for click/scroll: at the current position)")
               .number("y", "Y coordinate")
               .number("to_x", "drag: end X")
               .number("to_y", "drag: end Y")
               .str("button", "left (default), right or middle", false, {"left", "right", "middle"})
               .integer("clicks", "click: number of clicks (default 1)")
               .integer("scroll_y", "scroll: notches, positive = down")
               .integer("scroll_x", "scroll: notches, positive = right")
               .integer("steps", "drag: intermediate moves (default 20)")
               .integer("duration_ms", "drag: duration (default 400)")
               .strings("modifiers", "Keys held during the action: cmd, shift, alt/option, ctrl")
               .str("coordinates", "screenshot (default) or screen", false, {"screenshot", "screen"})
               .boolean("screenshot_after", "Return a screenshot afterwards")
               .integer("settle_ms", "Wait before that screenshot (default 500)"),
           annotations(false, true, false, false), tool_mouse});

    s.add({"keyboard", "Keyboard",
           "Type text and press keys in macOS with a virtual keyboard (goes to the focused app; no permissions "
           "needed). text: typed as keys (US layout) or pasted through the clipboard for other characters/long text "
           "(method=auto picks). keys: combinations like \"cmd+s\", \"cmd+shift+4\", \"return\", \"esc\", \"tab\", "
           "\"delete\" (backspace), \"forward_delete\", \"up\", \"f5\", \"cmd+space\"; several run in order, repeat "
           "times.",
           Schema()
               .str("text", "Text to type")
               .str("method", "auto (default), keys or paste", false, {"auto", "keys", "paste"})
               .strings("keys", "Key combinations to press in order")
               .integer("repeat", "Times to press the keys sequence (default 1)")
               .integer("delay_ms", "Pause between key combinations (default 60)")
               .integer("hold_ms", "How long each combination is held (default 40)")
               .integer("key_delay_ms", "Typing speed: ms per key (default 12)")
               .boolean("screenshot_after", "Return a screenshot afterwards")
               .integer("settle_ms", "Wait before that screenshot (default 500)"),
           annotations(false, true, false, false), tool_keyboard});

    s.add({"ui", "Accessibility (UI elements)",
           "Inspect and operate an app's UI elements through macOS accessibility (System Events): tree (elements "
           "with path, role, title, value, position; depth/max_nodes), find (by role and/or text), get (details and "
           "available actions), press, perform (an AX action like AXShowMenu, AXIncrement, AXConfirm), set_value "
           "(text fields, checkboxes, sliders), focus, click (real mouse click at the element's centre), menu "
           "(menu_path like \"File > Export...\"), activate. Targets the frontmost app unless app/bundle_id/pid. Needs "
           "Accessibility permission for SSH sessions in macOS; if it is missing the error explains how to grant it.",
           Schema()
               .str("action", "What to do", true, {"tree", "find", "get", "press", "perform", "set_value", "focus", "click", "menu", "activate"})
               .str("app", "App name (default: frontmost app)")
               .str("bundle_id", "App bundle id")
               .integer("pid", "App process id")
               .str("path", "Element path from tree/find, e.g. w0/2/5 (w<n> = window n, m = menu bar)")
               .integer("depth", "tree/find: levels (tree default 4, find default 12)")
               .integer("max_nodes", "tree: most elements (default 400)")
               .boolean("include_menu", "tree/find: include the menu bar")
               .str("role", "find: role, e.g. AXButton, button, AXTextField")
               .str("text", "find: text in title/name/description/value")
               .integer("max_results", "find: most results (default 50)")
               .str("menu_path", "menu: \"Menu > Item > Subitem\"")
               .any("value", "set_value: the new value")
               .str("ax_action", "perform: action name, e.g. AXShowMenu")
               .str("button", "click: left (default) or right")
               .number("timeout_s", "Seconds (default 90)"),
           annotations(false, true, false, false), tool_ui});

    s.add({"window", "Windows",
           "macOS windows: list (id, app, title, bounds in screen pixels; app filters), activate/hide/unhide an app, "
           "and through accessibility: move (x, y), resize (width, height), minimize, close, raise the window with "
           "index (0 = frontmost) of an app.",
           Schema()
               .str("action", "What to do", true, {"list", "activate", "hide", "unhide", "move", "resize", "minimize", "close", "raise"})
               .str("app", "App name or bundle id")
               .str("bundle_id", "App bundle id")
               .integer("pid", "App process id")
               .boolean("all", "list: include menu bar, Dock and other non-window layers")
               .integer("index", "move/resize/...: window index in the app (default 0)")
               .number("x", "move: left (points)")
               .number("y", "move: top (points)")
               .number("width", "resize: width (points)")
               .number("height", "resize: height (points)"),
           annotations(false, false, false, false), tool_window});

    s.add({"app", "Apps",
           "macOS apps: running (all=true includes background agents), installed (apps in the Applications folders; "
           "app filters), library (WSM's app library), launch/open (bundle_id, app name or path, a document path, or "
           "a url; args, env, new_instance, background; waits up to wait_s for a window; windows also appear on the "
           "Windows desktop), quit (force for a hung app), activate, hide, install (a .dmg, .pkg, .zip, .app or .xip "
           "from macOS or a Windows path, into destination, default /Applications), info (bundle id, versions, "
           "signature, entitlements, architectures).",
           Schema()
               .str("action", "What to do", true, {"running", "installed", "library", "launch", "open", "quit", "activate", "hide", "install", "info"})
               .str("bundle_id", "App bundle id, e.g. com.apple.Safari")
               .str("app", "App name or .app path (installed: filter)")
               .integer("pid", "quit/activate/hide: process id")
               .str("path", "launch: document to open; install: the installer; info: the .app")
               .str("url", "launch: URL to open")
               .strings("args", "launch: arguments for the app")
               .string_map("env", "launch: environment variables")
               .boolean("new_instance", "launch: another instance even if running")
               .boolean("background", "launch: don't bring it to the front")
               .boolean("hidden", "launch: start hidden")
               .boolean("fresh", "launch: don't restore windows")
               .number("wait_s", "launch: wait for a window (default 15; 0: don't)")
               .boolean("force", "quit: force quit")
               .boolean("all", "running: include background processes")
               .str("destination", "install: folder (default /Applications)")
               .number("timeout_s", "install: seconds (default 3600)"),
           annotations(false, true, false, true), tool_app});

    s.add({"clipboard", "Clipboard",
           "Get or set the macOS clipboard text.",
           Schema().str("action", "get or set", true, {"get", "set"}).str("text", "set: the text"),
           annotations(false, false, true, false), tool_clipboard});
}

} // namespace wsm::mcp
