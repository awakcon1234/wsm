// iOS Simulator UI automation for the MCP simulator tool: taps, swipes, typing, hardware
// buttons, the accessibility tree and waiting for elements. A Python helper runs in macOS and
// drives AXe (github.com/cameroncooke/AXe, GPL-3.0), which it downloads on first use to
// ~/.wsm-mcp/tools/axe rather than WSM bundling it. Coordinates are device points.

#include "mcp_internal.hpp"

#include "wsm/mcp_jobs.hpp"

namespace wsm::mcp {

namespace {

// argv[1]: the arguments as JSON. Prints {"text", "data"} on success; a message on stderr and
// exit 2 on failure.
// Two pieces: MSVC limits one string literal to 16 KB.
const char* kSimUiPy = R"PY(
import json, os, plistlib, shutil, subprocess, sys, tempfile, time

A = json.loads(sys.argv[1])
HOME = os.path.expanduser("~/.wsm-mcp/tools/axe")
AXE = os.path.join(HOME, "axe")
URL = "https://github.com/cameroncooke/AXe/releases/download/v2.2.0/AXe-macOS-v2.2.0-universal.tar.gz"


def die(msg):
    sys.stderr.write(msg.rstrip() + "\n")
    sys.exit(2)


def out(text, data=None):
    sys.stdout.write(json.dumps({"text": text, "data": data if data is not None else {}}))
    sys.exit(0)


def run(args, inp=None, timeout=60):
    p = subprocess.run(args, input=inp, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout)
    return p.returncode, p.stdout.decode("utf-8", "replace"), p.stderr.decode("utf-8", "replace")


def ensure_axe():
    if os.access(AXE, os.X_OK):
        return
    sys.stderr.write("Installing AXe (iOS Simulator UI automation, GPL-3.0) to %s\n" % HOME)
    tmp = tempfile.mkdtemp(prefix="wsm-axe")
    try:
        c, _, e = run(["curl", "-fsSL", "--retry", "2", "-o", tmp + "/axe.tgz", URL], timeout=300)
        if c != 0:
            die("Couldn't download AXe from %s: %s" % (URL, e.strip()))
        os.mkdir(tmp + "/x")
        c, _, e = run(["tar", "-xzf", tmp + "/axe.tgz", "-C", tmp + "/x"], timeout=120)
        if c != 0:
            die("Couldn't unpack AXe: " + e.strip())
        src = None
        for root, dirs, files in os.walk(tmp + "/x"):
            if "axe" in files and os.path.isfile(os.path.join(root, "axe")):
                src = root
                break
        if not src:
            die("The AXe download has no axe binary")
        if os.path.isdir(HOME):
            shutil.rmtree(HOME)
        os.makedirs(os.path.dirname(HOME), exist_ok=True)
        shutil.copytree(src, HOME, symlinks=True)
        os.chmod(AXE, 0o755)
        run(["xattr", "-dr", "com.apple.quarantine", HOME])
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def device():
    want = A.get("device") or "booted"
    c, o, e = run(["xcrun", "simctl", "list", "-j", "devices"])
    if c != 0:
        die("simctl list failed: " + e)
    devs = [d for l in json.loads(o)["devices"].values() for d in l]
    if want == "booted":
        hits = [d for d in devs if d.get("state") == "Booted"]
        if not hits:
            die("No simulator is booted (simulator action=boot)")
    else:
        hits = [d for d in devs if d.get("udid") == want] or [d for d in devs if d.get("name") == want]
        hits.sort(key=lambda d: d.get("state") != "Booted")
        if not hits:
            die("No simulator named or with UDID %s (simulator action=list)" % want)
        if hits[0].get("state") != "Booted":
            die("%s isn't booted (simulator action=boot)" % want)
    return hits[0]


def screen(dev):
    # Points and scale from the device type's profile (pixels / scale = points).
    cache = os.path.join(HOME, "screen-" + dev["udid"] + ".json")
    try:
        with open(cache) as f:
            return json.load(f)
    except Exception:
        pass
    c, o, e = run(["xcrun", "simctl", "list", "-j", "devicetypes"])
    s = None
    for t in json.loads(o).get("devicetypes", []) if c == 0 else []:
        if t.get("identifier") == dev.get("deviceTypeIdentifier"):
            try:
                with open(os.path.join(t["bundlePath"], "Contents/Resources/profile.plist"), "rb") as f:
                    p = plistlib.load(f)
                sc = float(p.get("mainScreenScale", 1)) or 1
                s = {"scale": sc, "width": int(round(p["mainScreenWidth"] / sc)), "height": int(round(p["mainScreenHeight"] / sc))}
            except Exception:
                pass
    if s is None:
        return {"scale": 0, "width": 0, "height": 0}
    try:
        os.makedirs(HOME, exist_ok=True)
        with open(cache, "w") as f:
            json.dump(s, f)
    except Exception:
        pass
    return s


def axe(args, inp=None, timeout=60):
    c, o, e = run([AXE] + args + ["--udid", UDID], inp, timeout)
    if c != 0:
        die("axe %s failed: %s" % (args[0], (e or o).strip()))
    return o


def tree():
    o = axe(["describe-ui"], timeout=90)
    try:
        roots = json.loads(o)
    except ValueError:
        die("axe describe-ui gave no JSON: " + o[:400])
    if isinstance(roots, dict):
        roots = [roots]
    flat = []

    def walk(n, depth):
        f = n.get("frame") or {}
        e = {
            "type": n.get("type") or n.get("role") or "",
            "label": n.get("AXLabel") or "",
            "value": n.get("AXValue") if n.get("AXValue") is not None else "",
            "title": n.get("title") or "",
            "id": n.get("AXUniqueId") or "",
            "x": f.get("x", 0), "y": f.get("y", 0), "width": f.get("width", 0), "height": f.get("height", 0),
            "enabled": n.get("enabled", True),
            "depth": depth,
        }
        if not isinstance(e["value"], str):
            e["value"] = str(e["value"])
        e["center"] = [round(e["x"] + e["width"] / 2.0, 1), round(e["y"] + e["height"] / 2.0, 1)]
        flat.append(e)
        for ch in n.get("children") or []:
            walk(ch, depth + 1)

    for r in roots:
        walk(r, 0)
    return flat


def text_of(e):
    return " ".join(x for x in (e["label"], e["title"], e["value"]) if x)


def matches(e, q):
    if q.get("id") and e["id"] != q["id"]:
        return False
    if q.get("type") and e["type"].lower() != q["type"].lower():
        return False
    t = q.get("label") or q.get("text") or ""
    if t:
        hay = [e["label"], e["title"], e["value"]]
        if q.get("exact"):
            return any(h == t for h in hay)
        return any(t.lower() in h.lower() for h in hay)
    return bool(q.get("id") or q.get("type"))


def query():
    keys = ("label", "id", "type", "exact") if A.get("action") == "type" else ("label", "text", "id", "type", "exact")
    return {k: A.get(k) for k in keys if A.get(k)}


def describe(e):
    s = e["type"] or "?"
    if e["label"]:
        s += " %s" % json.dumps(e["label"], ensure_ascii=False)
    if e["title"] and e["title"] != e["label"]:
        s += " title=%s" % json.dumps(e["title"], ensure_ascii=False)
    if e["value"]:
        s += " value=%s" % json.dumps(e["value"][:80], ensure_ascii=False)
    if e["id"]:
        s += " id=%s" % e["id"]
    if not e["enabled"]:
        s += " (disabled)"
    if not visible(e):
        return s + " (off screen)"
    return s + " @%d,%d %dx%d" % (e["x"], e["y"], e["width"], e["height"])


def visible(e):
    w, h = SC["width"] or 100000, SC["height"] or 100000
    cx, cy = e["center"]
    return e["width"] > 0 and e["height"] > 0 and 0 <= cx < w and 0 <= cy < h


def interesting(e):
    if e["type"] in ("Group", "GenericElement", "Other") and not (e["label"] or e["value"] or e["title"]):
        return False
    return bool(e["label"] or e["title"] or e["value"] or e["id"]) or e["type"] in (
        "Button", "TextField", "SecureTextField", "TextArea", "Switch", "Slider", "Link", "Cell", "SearchField")


def find(flat, q, onscreen=True):
    hits = [e for e in flat if matches(e, q)]
    return [e for e in hits if visible(e)] if onscreen else hits


def alert_note(flat):
    for e in flat:
        if e["type"] in ("Alert", "Sheet") or (e["type"] == "Application" and e["label"] in ("SpringBoard",)):
            return "Note: a system alert or sheet seems to cover the app: %s" % describe(e)
    return ""


def pick(flat, q, what):
    hits = find(flat, q)
    if not hits:
        off = find(flat, q, False)
        if off:
            die("%s: scroll it into view first (swipe)" % describe(off[0]))
        names = [describe(e) for e in flat if interesting(e) and e["depth"] > 0 and visible(e)][:40]
        note = alert_note(flat)
        die("No element on screen matches %s. Elements on screen:\n%s%s" % (json.dumps(q, ensure_ascii=False),
            "\n".join(names) or "(none)", "\n" + note if note else ""))
    i = int(A.get("index", 0) or 0)
    if i < 0 or i >= len(hits):
        die("index %d is out of range: %d elements match" % (i, len(hits)))
    return hits[i], len(hits)


def to_points(x, y, sc):
    if (A.get("units") or "points") == "pixels":
        if not sc["scale"]:
            die("Couldn't find this device's screen scale; pass points")
        return x / sc["scale"], y / sc["scale"]
    return x, y


def fmt(v):
    return ("%.2f" % float(v)).rstrip("0").rstrip(".")


)PY" R"PY(KEYS = {"return": 40, "enter": 40, "escape": 41, "delete": 42, "backspace": 42, "tab": 43, "space": 44}

action = A.get("action")
dev = device()
UDID = dev["udid"]
sc = screen(dev)
SC = sc
info = {"udid": UDID, "name": dev.get("name"), "points": [sc["width"], sc["height"]], "scale": sc["scale"]}

if action == "info":
    out("%s %s: %dx%d points, scale %s" % (dev.get("name"), UDID, sc["width"], sc["height"], fmt(sc["scale"])), info)

ensure_axe()

if action == "ui_tree":
    flat = tree()
    q = query()
    rows = [e for e in flat if (matches(e, q) if q else (A.get("all") or interesting(e)))]
    lim = int(A.get("max_elements", 200) or 200)
    lines = ["%s%s" % ("  " * min(e["depth"], 8), describe(e)) for e in rows[:lim]]
    if len(rows) > lim:
        lines.append("... %d more (max_elements)" % (len(rows) - lim))
    note = alert_note(flat)
    head = "%d elements (frames in points; the screen is %dx%d)" % (len(rows), sc["width"], sc["height"])
    out("\n".join([head] + lines + ([note] if note else [])), dict(info, elements=rows[:lim]))

if action in ("tap", "tap_element", "long_press"):
    q = query()
    if action == "tap_element" or (q and A.get("x") is None):
        if not q:
            die("tap_element needs label, text, id or type")
        e, n = pick(tree(), q, "tap")
        x, y = e["center"]
        what = describe(e) + ("" if n == 1 else " (match %d of %d)" % (int(A.get("index", 0) or 0) + 1, n))
    else:
        if A.get("x") is None or A.get("y") is None:
            die("x and y (device points) are required, or label/text/id to tap an element")
        x, y = to_points(float(A["x"]), float(A["y"]), sc)
        what = "%s,%s" % (fmt(x), fmt(y))
    if action == "long_press":
        axe(["touch", "-x", fmt(x), "-y", fmt(y), "--down", "--up", "--delay", fmt(A.get("duration_s") or 1.0)])
    else:
        args = ["tap", "-x", fmt(x), "-y", fmt(y)]
        axe(args)
        if A.get("count") and int(A["count"]) > 1:
            for _ in range(int(A["count"]) - 1):
                time.sleep(0.08)
                axe(args)
    out("%s %s" % ("Long-pressed" if action == "long_press" else "Tapped", what), dict(info, x=x, y=y))

if action == "swipe":
    d = A.get("direction")
    if d:
        w, h = sc["width"] or 390, sc["height"] or 844
        cx, cy = A.get("x"), A.get("y")
        cx = float(cx) if cx is not None else w / 2.0
        cy = float(cy) if cy is not None else h / 2.0
        dist = float(A.get("distance") or (h * 0.4 if d in ("up", "down") else w * 0.6))
        dx, dy = {"up": (0, -1), "down": (0, 1), "left": (-1, 0), "right": (1, 0)}.get(d, (None, None))
        if dx is None:
            die("direction must be up, down, left or right (the way the finger moves)")
        x1, y1 = cx - dx * dist / 2, cy - dy * dist / 2
        x2, y2 = cx + dx * dist / 2, cy + dy * dist / 2
    else:
        for k in ("x", "y", "to_x", "to_y"):
            if A.get(k) is None:
                die("swipe needs x, y, to_x, to_y (or direction)")
        x1, y1 = to_points(float(A["x"]), float(A["y"]), sc)
        x2, y2 = to_points(float(A["to_x"]), float(A["to_y"]), sc)
    x1, x2 = [min(max(v, 1), (sc["width"] or 10000) - 1) for v in (x1, x2)]
    y1, y2 = [min(max(v, 1), (sc["height"] or 10000) - 1) for v in (y1, y2)]
    axe(["swipe", "--start-x", fmt(x1), "--start-y", fmt(y1), "--end-x", fmt(x2), "--end-y", fmt(y2),
         "--duration", fmt(A.get("duration_s") or 0.3)])
    out("Swiped %s,%s -> %s,%s" % (fmt(x1), fmt(y1), fmt(x2), fmt(y2)), dict(info, start=[x1, y1], end=[x2, y2]))

if action == "type":
    t = A.get("text")
    if t is None:
        die("text is required")
    pre = ""
    q = query()
    if q:
        e, _ = pick(tree(), q, "type into")
        axe(["tap", "-x", fmt(e["center"][0]), "-y", fmt(e["center"][1])])
        time.sleep(0.35)
        pre = "Tapped %s, then " % describe(e)
    how = "typed"
    if A.get("clear"):
        # Select all, then delete.
        axe(["key-combo", "--modifiers", "227", "--key", "4"])
        time.sleep(0.15)
        axe(["key", "42"])
        pre += "cleared the field, "
    if t:
        # Keys from the simulator's keyboard layout; AXe refuses before typing anything when the
        # layout has no key for a character (Vietnamese, CJK, emoji on a US layout).
        c, o, e = run([AXE, "type", "--stdin", "--udid", UDID], t.encode("utf-8"), max(60, len(t) // 5))
        if c != 0:
            # Through the device pasteboard and Command-V. iOS asks whether the app may paste
            # from CoreSimulatorBridge: allow it.
            c, _, e = run(["xcrun", "simctl", "pbcopy", UDID], t.encode("utf-8"))
            if c != 0:
                die("pbcopy failed: " + e)
            time.sleep(0.2)
            axe(["key-combo", "--modifiers", "227", "--key", "25"])
            how = "pasted"
            end = time.time() + 2.5
            while time.time() < end:
                time.sleep(0.4)
                b = find(tree(), {"label": "Allow Paste", "exact": True})
                if b:
                    axe(["tap", "-x", fmt(b[0]["center"][0]), "-y", fmt(b[0]["center"][1])])
                    how = "pasted (allowed the paste prompt)"
                    break
    if A.get("submit"):
        axe(["key", "40"])
    msg = pre + ("%s %d characters" % (how, len(t)) if t else "")
    if A.get("submit"):
        msg += (" and " if t else "") + "pressed return"
    msg = msg.rstrip(", ")
    out((msg[:1].upper() + msg[1:]) if msg else "Nothing to type", info)

if action == "key":
    k = str(A.get("key") or "")
    code = KEYS.get(k.lower(), None)
    if code is None:
        if not k.isdigit():
            die("key: one of %s, or a HID usage number" % ", ".join(sorted(KEYS)))
        code = int(k)
    for _ in range(max(1, int(A.get("count") or 1))):
        axe(["key", str(code)])
    out("Pressed %s" % k, info)

ACCEPT = ("Allow Paste", "Allow While Using App", "Allow Once", "Allow", "OK", "Continue", "Open", "Yes", "Done")
DISMISS = ("Don’t Allow Paste", "Don't Allow Paste", "Don’t Allow", "Don't Allow", "Not Now", "Cancel", "Close", "No", "Later")

if action == "alert":
    flat = tree()
    box = None
    for e in flat:
        if e["type"] in ("Alert", "Sheet") and visible(e):
            box = e
            break
    if box is None:
        out("No alert or sheet is showing", dict(info, alert=None))
    i = flat.index(box)
    buttons = []
    for e in flat[i + 1:]:
        if e["depth"] <= box["depth"]:
            break
        if e["type"] == "Button" and visible(e) and (e["label"] or e["title"]):
            buttons.append(e)
    texts = [e["label"] or e["value"] for e in flat[i + 1:i + 40] if e["type"] == "StaticText" and (e["label"] or e["value"])]
    names = [b["label"] or b["title"] for b in buttons]
    op = A.get("value") or "list"
    want = A.get("label") or A.get("text")
    if op == "list" and not want:
        out("%s\nButtons: %s" % (describe(box) + ("\n" + "\n".join(texts) if texts else ""), ", ".join(names) or "(none)"),
            dict(info, alert=box, buttons=names, texts=texts))
    choice = None
    if want:
        choice = next((b for b in buttons if (b["label"] or b["title"]).lower() == want.lower()), None) or \
                 next((b for b in buttons if want.lower() in (b["label"] or b["title"]).lower()), None)
    else:
        prefs = ACCEPT if op == "accept" else DISMISS if op == "dismiss" else None
        if prefs is None:
            die("alert: value list, accept or dismiss (or label = the button)")
        for p in prefs:
            choice = next((b for b in buttons if (b["label"] or b["title"]) == p), None)
            if choice:
                break
        if choice is None and buttons:
            # iOS puts the default (accepting) button last, the cancel button first.
            choice = buttons[-1] if op == "accept" else buttons[0]
    if choice is None:
        die("No such button. Buttons: %s" % (", ".join(names) or "(none)"))
    axe(["tap", "-x", fmt(choice["center"][0]), "-y", fmt(choice["center"][1])])
    out("Tapped %s on %s" % (json.dumps(choice["label"] or choice["title"], ensure_ascii=False), box["label"] or box["type"]),
        dict(info, tapped=choice["label"] or choice["title"], buttons=names))

if action == "button":
    b = A.get("value") or A.get("button") or "home"
    if b not in ("home", "lock", "side-button", "siri", "apple-pay"):
        die("button: home, lock, side-button, siri or apple-pay")
    axe(["button", b])
    out("Pressed the %s button" % b, info)

if action == "wait_for":
    q = query()
    if not q:
        die("wait_for needs label, text, id or type")
    gone = bool(A.get("gone"))
    deadline = time.time() + float(A.get("timeout_s") or 20)
    tries = 0
    while True:
        tries += 1
        flat = tree()
        hits = find(flat, q)
        if bool(hits) != gone:
            if gone:
                out("Gone after %d checks" % tries, dict(info, found=False))
            e = hits[0]
            out("Found %s" % describe(e), dict(info, found=True, element=e, matches=len(hits)))
        if time.time() >= deadline:
            names = [describe(e) for e in flat if interesting(e) and e["depth"] > 0 and visible(e)][:30]
            note = alert_note(flat)
            die("Timed out: %s %s. On screen now:\n%s%s" % (json.dumps(q, ensure_ascii=False),
                "is still there" if gone else "didn't appear", "\n".join(names), "\n" + note if note else ""))
        time.sleep(float(A.get("interval_s") or 0.5))

die("Unknown action " + str(action))
)PY";

} // namespace

std::string simulator_ui_command(const Value& args) {
    return "/usr/bin/python3 -c \"$(printf %s " + mcp_jobs::b64_encode(kSimUiPy) + " | base64 -D)\" " + q(args.dump());
}

Value simulator_ui(const Value& args, CallContext* ctx, double timeout_s) {
    GuestOptions o;
    o.ctx = ctx;
    o.timeout_s = timeout_s;
    o.killable = true;
    const ProcResult p = guest("exec " + simulator_ui_command(args), o);
    if (p.cancelled) throw ToolError("Cancelled");
    if (p.timed_out) throw ToolError("Timed out after " + std::to_string(static_cast<int>(timeout_s)) + " s");
    Value v;
    if (p.exit_code != 0 || !Value::parse(trim(p.out), v)) {
        std::string err = trim(p.err);
        // The download notice is progress, not the error.
        const auto at = err.find("Installing AXe");
        if (at == 0) {
            const auto nl = err.find('\n');
            err = nl == std::string::npos ? std::string() : trim(err.substr(nl + 1));
        }
        throw ToolError(err.empty() ? "The simulator helper failed (exit " + std::to_string(p.exit_code) + "): " + clip(trim(p.out), 2000) : err);
    }
    return v;
}

} // namespace wsm::mcp
