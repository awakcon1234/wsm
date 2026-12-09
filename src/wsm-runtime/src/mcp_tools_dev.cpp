// MCP tools for building, signing and testing: Xcode, the iOS Simulator, physical devices,
// code signing, system information, logs, processes, waiting for conditions, port forwarding
// and packages (Homebrew).

#include "mcp_internal.hpp"

#include "wsm/daemon_client.hpp"
#include "wsm/runtime_password.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <mutex>
#include <sstream>

namespace wsm::mcp {

namespace {

void check_identifier(const std::string& v, const char* what) {
    for (char c : v)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '-' && c != '_')
            throw ToolError(std::string("Invalid ") + what + ": " + v);
}

std::string device_of(const Value& a) {
    const std::string d = a.get_string("device", "booted");
    return q(d);
}

std::string runtime_password() {
    std::string pw, err;
    if (!wsm::runtime::read_runtime_password(wsm_root(), pw, err) || pw.empty())
        throw ToolError("Couldn't read the macOS account password WSM keeps" + (err.empty() ? std::string() : ": " + err));
    return pw;
}

// Unlocks the login keychain for codesign over SSH (no GUI prompt possible there).
std::string unlock_keychain_script() {
    const std::string pw = runtime_password();
    return "KC=\"$HOME/Library/Keychains/login.keychain-db\"\n"
           "security unlock-keychain -p " + q(pw) + " \"$KC\" >/dev/null 2>&1 || "
           "{ echo 'Could not unlock the login keychain' >&2; exit 1; }\n"
           "security set-keychain-settings -t 7200 -l \"$KC\" >/dev/null 2>&1\n"
           "security list-keychains -d user -s \"$KC\" $(security list-keychains -d user | tr -d '\"' | grep -v login.keychain) >/dev/null 2>&1\n";
}

std::string partition_list_script() {
    return "security set-key-partition-list -S apple-tool:,apple:,codesign: -s -k " + q(runtime_password()) +
           " \"$KC\" >/dev/null 2>&1\n";
}

ToolResult run_script(const std::string& script, CallContext& ctx, double timeout_s, bool login = true, size_t max_chars = 30000,
                      const std::string& stdin_data = {}) {
    GuestOptions o;
    o.ctx = &ctx;
    o.login = login;
    o.killable = true;
    o.progress = true;
    o.timeout_s = timeout_s;
    o.stdin_data = stdin_data;
    return process_result(guest(script, o), max_chars);
}

std::string text_of(const ToolResult& r) {
    return r.content.size() ? r.content.at(0).get_string("text") : std::string();
}

} // namespace

// =====================================================================================
// xcode
// =====================================================================================

static ToolResult tool_xcode(const Value& a, CallContext& ctx) {
    const std::string action = a.get_string("action", "build");
    const double timeout = std::clamp<double>(a.get_number("timeout_s", 3600), 10, 8 * 3600);

    if (action == "version") return run_script("xcode-select -p; xcodebuild -version; xcrun swift --version 2>&1 | head -n 2", ctx, 60);
    if (action == "sdks") return run_script("xcodebuild -showsdks", ctx, 120);
    if (action == "setup") {
        std::string s =
            "x=$(ls -d /Applications/Xcode*.app 2>/dev/null | sort | tail -n 1)\n"
            "[ -n \"$x\" ] || { echo 'Xcode is not in /Applications. Install it with the app tool (action=install, path=Xcode_*.xip) '"
            "'or from the App Store first.' >&2; exit 2; }\n"
            "echo \"Using $x\"; sudo -n xcode-select -s \"$x/Contents/Developer\" || exit 1\n"
            "sudo -n xcodebuild -license accept || exit 1\n"
            "sudo -n xcodebuild -runFirstLaunch || exit 1\n";
        for (const auto& p : a.get_strings("platforms")) {
            check_identifier(p, "platform");
            s += "echo \"Downloading the " + p + " platform (several GB)...\"; xcodebuild -downloadPlatform " + p + " || exit 1\n";
        }
        s += "xcodebuild -version; echo; xcrun simctl list runtimes\n";
        return run_script(s, ctx, timeout);
    }

    // Arguments shared by xcodebuild actions.
    std::string args;
    const std::string project = a.get_string("project"), workspace = a.get_string("workspace");
    if (!workspace.empty()) args += " -workspace " + gpath(workspace);
    else if (!project.empty()) args += " -project " + gpath(project);
    if (!a.get_string("scheme").empty()) args += " -scheme " + q(a.get_string("scheme"));
    if (!a.get_string("target").empty()) args += " -target " + q(a.get_string("target"));
    if (!a.get_string("configuration").empty()) args += " -configuration " + q(a.get_string("configuration"));
    if (!a.get_string("sdk").empty()) args += " -sdk " + q(a.get_string("sdk"));
    std::vector<std::string> destinations = a.get_strings("destination");
    if (!a.get_string("simulator").empty())
        destinations.push_back("platform=iOS Simulator,name=" + a.get_string("simulator") +
                               (a.get_string("os").empty() ? "" : ",OS=" + a.get_string("os")));
    if (destinations.empty() && action == "archive" && a.get_string("sdk").empty()) destinations.push_back("generic/platform=iOS");
    for (const auto& d : destinations) args += " -destination " + q(d);
    if (!a.get_string("derived_data").empty()) args += " -derivedDataPath " + gpath(a.get_string("derived_data"));
    if (!a.get_string("test_plan").empty()) args += " -testPlan " + q(a.get_string("test_plan"));
    for (const auto& t : a.get_strings("only_testing")) args += " " + q("-only-testing:" + t);
    for (const auto& t : a.get_strings("skip_testing")) args += " " + q("-skip-testing:" + t);
    if (a.get_bool("allow_provisioning_updates")) args += " -allowProvisioningUpdates";
    if (a.contains("parallel_testing")) args += std::string(" -parallel-testing-enabled ") + (a.get_bool("parallel_testing") ? "YES" : "NO");
    const Value& settings = a["build_settings"];
    for (size_t i = 0; settings.is_object() && i < settings.keys().size(); ++i)
        args += " " + q(settings.keys()[i] + "=" + settings.value_at(i).as_string());
    if (a.get_string("code_signing") == "none")
        args += " CODE_SIGNING_ALLOWED=NO CODE_SIGNING_REQUIRED=NO CODE_SIGN_IDENTITY=''";
    for (const auto& x : a.get_strings("extra_args")) args += " " + q(x);

    std::string pre;
    const std::string cwd = a.get_string("cwd");
    if (!cwd.empty()) pre += "cd " + gpath(cwd) + " || exit 1\n";
    if (a.get_string("code_signing") != "none" && action != "list" && action != "settings" && action != "destinations") {
        try { pre += unlock_keychain_script(); } catch (const ToolError&) { /* no password: signing may still work */ }
    }

    if (action == "list") return run_script(pre + "xcodebuild -list -json" + args, ctx, 300);
    if (action == "settings") {
        std::string filter;
        for (const auto& k : a.get_strings("keys")) filter += (filter.empty() ? "" : "|") + k;
        return run_script(pre + "xcodebuild -showBuildSettings" + args +
                          (filter.empty() ? std::string() : " | grep -E " + q("^ *(" + filter + ") = ")), ctx, 300, true, 60000);
    }
    if (action == "destinations") return run_script(pre + "xcodebuild -showdestinations" + args, ctx, 300);
    if (action == "resolve_packages") return run_script(pre + "xcodebuild -resolvePackageDependencies" + args, ctx, timeout);

    std::string verb;
    std::string result_bundle = a.get_string("result_bundle");
    if (action == "build") verb = "build";
    else if (action == "test") verb = "test";
    else if (action == "build_for_testing") verb = "build-for-testing";
    else if (action == "test_without_building") verb = "test-without-building";
    else if (action == "clean") verb = "clean";
    else if (action == "analyze") verb = "analyze";
    else if (action == "archive") {
        const std::string archive = a.get_string("archive_path", "~/.wsm-mcp/archives/" + (a.get_string("scheme").empty() ? std::string("app") : a.get_string("scheme")) + ".xcarchive");
        verb = "archive -archivePath " + gpath(archive);
    } else if (action == "export_archive") {
        const std::string archive = a.get_string("archive_path");
        if (archive.empty()) throw ToolError("archive_path is required");
        std::string plist_setup;
        std::string plist = a.get_string("export_options_plist");
        if (plist.empty()) {
            Value opts = a["export_options"].is_object() ? a["export_options"] : obj({{"method", "debugging"}});
            plist_setup = "P=$(mktemp -t wsmexport).plist; printf %s " + q(opts.dump()) +
                          " > \"$P.json\" && plutil -convert xml1 \"$P.json\" -o \"$P\" || exit 1\n";
            plist = "$P";
        }
        const std::string export_path = a.get_string("export_path", "~/.wsm-mcp/exports/" + (a.get_string("scheme").empty() ? std::string("app") : a.get_string("scheme")));
        const std::string cmd = pre + plist_setup + "xcodebuild -exportArchive -archivePath " + gpath(archive) + " -exportPath " +
                                gpath(export_path) + " -exportOptionsPlist " + (plist == "$P" ? std::string("\"$P\"") : gpath(plist)) +
                                (a.get_bool("allow_provisioning_updates") ? " -allowProvisioningUpdates" : "") +
                                " && echo && ls -la " + gpath(export_path);
        return run_script(cmd, ctx, timeout);
    } else if (action == "custom") {
        verb = "";
    } else {
        throw ToolError("Unknown action: " + action);
    }
    const bool testing = action == "test" || action == "test_without_building";
    if (testing && result_bundle.empty()) result_bundle = "~/.wsm-mcp/results/" + std::to_string(GetTickCount64()) + ".xcresult";
    if (!result_bundle.empty()) args += " -resultBundlePath " + gpath(result_bundle);

    const std::string command = "xcodebuild" + args + (verb.empty() ? "" : " " + verb);
    if (a.get_bool("background")) {
        Value job = obj({{"action", "start"}, {"command", "NSUnbufferedIO=YES " + command}, {"name", "xcodebuild " + action}});
        if (!cwd.empty()) job.set("cwd", cwd);
        ToolResult r = run_job_tool(job, ctx);
        r.content = arr({obj({{"type", "text"}, {"text", text_of(r) + "\nFollow it with the job tool (action=wait/output)." +
                                                          (result_bundle.empty() ? "" : " Results: " + result_bundle)}})});
        return r;
    }
    const std::string log = "~/.wsm-mcp/logs/xcodebuild-" + std::to_string(GetTickCount64()) + ".log";
    const std::string script =
        pre + "mkdir -p ~/.wsm-mcp/logs; L=" + log + "\n"
        "setopt pipefail 2>/dev/null || set -o pipefail\n"
        "NSUnbufferedIO=YES " + command + " 2>&1 | tee \"$L\" | grep --line-buffered -E "
        "'^(Compile|Ld |CodeSign|ProcessInfoPlistFile|PhaseScriptExecution|Test Case|Test Suite|\\*\\*|Testing started|.*error:)' > /dev/null\n"
        "rc=$?\n"
        "echo \"__WSM__ exit $rc\"; echo \"__WSM__ log $L\"\n"
        "echo '__WSM__ errors'; grep -E '(^|: )(fatal )?error:|^error:' \"$L\" | sort -u | head -n 60\n"
        "echo '__WSM__ warnings'; grep -cE 'warning:' \"$L\"\n" +
        std::string(a.get_bool("include_warnings") ? "grep -E 'warning:' \"$L\" | sort -u | head -n 40\n" : "") +
        "echo '__WSM__ tests'; grep -E \"Test Case .* failed|Executed [0-9]+ test|Test run with|✘|failed \\(|Failing tests:|^\\s+[A-Za-z0-9_]+/[A-Za-z0-9_]+\\(\\)\" \"$L\" | head -n 80\n"
        "echo '__WSM__ status'; grep -E '^\\*\\* .* \\*\\*' \"$L\" | tail -n 3\n"
        "echo '__WSM__ tail'; tail -n " + std::to_string(std::clamp<long long>(a.get_int("tail_lines", 25), 0, 500)) + " \"$L\"\n" +
        (result_bundle.empty() ? std::string() :
         "echo '__WSM__ xcresult'; [ -d " + gpath(result_bundle) + " ] && { xcrun xcresulttool get test-results summary --path " +
         gpath(result_bundle) + " --compact 2>/dev/null || xcrun xcresulttool get --path " + gpath(result_bundle) +
         " --format json 2>/dev/null | head -c 4000; } | head -c 30000\n") +
        "exit $rc\n";
    GuestOptions o;
    o.ctx = &ctx;
    o.login = true;
    o.killable = true;
    o.progress = true;
    o.timeout_s = timeout;
    const ProcResult r = guest(script, o);
    // Sections
    std::map<std::string, std::string> sec;
    std::string current = "pre";
    for (const auto& line : split_lines(json::sanitize_utf8(r.out))) {
        if (line.rfind("__WSM__ ", 0) == 0) {
            const std::string rest = line.substr(8);
            const auto sp = rest.find(' ');
            current = sp == std::string::npos ? rest : rest.substr(0, sp);
            if (sp != std::string::npos) sec[current] = rest.substr(sp + 1);
            continue;
        }
        sec[current] += line + "\n";
    }
    const int rc = std::atoi(sec["exit"].c_str());
    std::string text;
    if (r.timed_out) text = "xcodebuild timed out after " + std::to_string(static_cast<int>(r.seconds)) + " s and was stopped.\n";
    else if (r.cancelled) text = "Cancelled.\n";
    else text = std::string(rc == 0 ? "Succeeded" : "FAILED") + " (xcodebuild " + action + ", exit " + std::to_string(rc) + ", " +
                std::to_string(static_cast<int>(r.seconds)) + " s).\n";
    if (!trim(sec["status"]).empty()) text += trim(sec["status"]) + "\n";
    if (!trim(sec["errors"]).empty()) text += "\nErrors:\n" + clip(sec["errors"], 20000);
    const std::string warnings = trim(sec["warnings"]);
    if (!warnings.empty() && warnings != "0") {
        const auto nl = warnings.find('\n');
        text += "\nWarnings: " + warnings.substr(0, nl) + (nl == std::string::npos ? "" : "\n" + clip(warnings.substr(nl + 1), 10000)) + "\n";
    }
    if (!trim(sec["tests"]).empty()) text += "\nTests:\n" + clip(sec["tests"], 15000);
    if (!trim(sec["xcresult"]).empty()) text += "\nResult summary (" + result_bundle + "):\n" + clip(trim(sec["xcresult"]), 15000) + "\n";
    if (!trim(sec["tail"]).empty()) text += "\nLast lines:\n" + clip(sec["tail"], 10000);
    if (!trim(r.err).empty() && rc != 0) text += "\nstderr:\n" + clip(r.err, 5000);
    text += "\nFull log in macOS: " + trim(sec["log"]) + " (file_read or file_search it).";
    ToolResult res = ToolResult::text(text);
    res.is_error = rc != 0 || r.timed_out || r.cancelled;
    res.structured = obj({{"exit_code", rc}, {"log", trim(sec["log"])}, {"seconds", r.seconds}});
    if (!result_bundle.empty()) res.structured.set("result_bundle", result_bundle);
    return res;
}

// =====================================================================================
// simulator
// =====================================================================================

static ToolResult tool_simulator(const Value& a, CallContext& ctx) {
    const std::string action = a.get_string("action", "list");
    const std::string dev = device_of(a);
    const std::string bundle = a.get_string("bundle_id");
    if (!bundle.empty()) check_identifier(bundle, "bundle id");
    auto need_bundle = [&] { if (bundle.empty()) throw ToolError("bundle_id is required"); };

    // In-app UI through AXe: device points, no Simulator window needed.
    if (action == "tap" || action == "tap_element" || action == "long_press" || action == "swipe" || action == "type" ||
        action == "key" || action == "button" || action == "ui_tree" || action == "wait_for" || action == "screen_info" ||
        action == "alert") {
        Value args = a;
        args.set("action", action == "screen_info" ? std::string("info") : action);
        const double wait = action == "wait_for" ? std::clamp<double>(a.get_number("timeout_s", 20), 1, 600) : 0;
        if (action == "wait_for") args.set("timeout_s", wait);
        // The first use downloads AXe (a few MB).
        const Value r = simulator_ui(args, &ctx, 240 + wait);
        const bool acted = action != "ui_tree" && action != "wait_for" && action != "screen_info" &&
                           !(action == "alert" && a.get_string("value", "list") == "list" && a.get_string("label").empty());
        if (!(acted ? a.get_bool("screenshot_after") : false)) return result_with(r.get_string("text"), r["data"]);
        Sleep(static_cast<DWORD>(std::clamp<long long>(a.get_int("settle_ms", 500), 0, 10000)));
        Value shot = obj({{"device", a.get_string("device", "booted")}});
        ToolResult img = simulator_screenshot(shot, ctx);
        Value content = arr({obj({{"type", "text"}, {"text", r.get_string("text")}})});
        for (const auto& c : img.content.items()) content.push(c);
        img.content = content;
        return img;
    }

    if (action == "list") {
        GuestOptions o;
        o.ctx = &ctx;
        o.timeout_s = 120;
        const std::string out = guest_ok(std::string("xcrun simctl list -j devices") + (a.get_bool("all") ? "" : " available"), o);
        Value v;
        if (!Value::parse(out, v)) return ToolResult::text(out);
        std::string text;
        const Value& devs = v["devices"];
        for (size_t i = 0; i < devs.keys().size(); ++i) {
            const Value& list = devs.value_at(i);
            if (list.size() == 0) continue;
            std::string rt = devs.keys()[i];
            const auto dot = rt.rfind('.');
            if (dot != std::string::npos) rt = rt.substr(dot + 1);
            text += rt + ":\n";
            for (const auto& d : list.items())
                text += "  " + d.get_string("name") + "  " + d.get_string("udid") + "  " + d.get_string("state") +
                        (d.get_bool("isAvailable", true) ? "" : " (unavailable)") + "\n";
        }
        return result_with(text.empty() ? "No simulators. Create one (action=create) or download a platform (xcode action=setup)." : text, v);
    }
    if (action == "runtimes") return run_script("xcrun simctl list runtimes", ctx, 120);
    if (action == "device_types") return run_script("xcrun simctl list devicetypes", ctx, 120);
    if (action == "create") {
        const std::string name = a.get_string("name", a.get_string("device_type", "iPhone"));
        const std::string type = a.get_string("device_type");
        if (type.empty()) throw ToolError("device_type is required, e.g. \"iPhone 16\" (see action=device_types)");
        std::string rt = a.get_string("runtime");
        if (!rt.empty() && rt.find("com.apple.") != 0) {
            // "iOS 18.2" -> com.apple.CoreSimulator.SimRuntime.iOS-18-2
            std::string id;
            for (char c : rt) id += (c == ' ' || c == '.') ? '-' : c;
            rt = "com.apple.CoreSimulator.SimRuntime." + id;
        }
        return run_script("xcrun simctl create " + q(name) + " " + q(type) + (rt.empty() ? "" : " " + q(rt)), ctx, 120);
    }
    if ((action == "delete" || action == "erase") && a.get_string("device").empty())
        throw ToolError("device is required for " + action + " (a UDID or name; 'unavailable' or 'all' where simctl allows)");
    if (action == "delete") return run_script("xcrun simctl delete " + dev, ctx, 120);
    if (action == "boot") {
        std::string s = "xcrun simctl bootstatus " + dev + " -b || exit 1\n";
        if (a.get_bool("show", true)) s += "open -a Simulator\n";
        s += "echo booted";
        return run_script(s, ctx, std::clamp<double>(a.get_number("timeout_s", 600), 30, 3600));
    }
    if (action == "shutdown") return run_script("xcrun simctl shutdown " + (a.get_string("device") == "all" ? std::string("all") : dev), ctx, 120);
    if (action == "erase") return run_script("xcrun simctl erase " + (a.get_string("device") == "all" ? std::string("all") : dev), ctx, 300);
    if (action == "install") {
        const std::string app = a.get_string("app_path");
        if (app.empty()) throw ToolError("app_path (a built .app for the simulator) is required");
        return run_script("xcrun simctl install " + dev + " " + gpath(app) + " && echo installed && "
                          "/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' " + gpath(app) + "/Info.plist", ctx, 600);
    }
    if (action == "uninstall") { need_bundle(); return run_script("xcrun simctl uninstall " + dev + " " + q(bundle), ctx, 120); }
    if (action == "launch") {
        need_bundle();
        std::string env;
        const Value& e = a["env"];
        for (size_t i = 0; e.is_object() && i < e.keys().size(); ++i) env += "SIMCTL_CHILD_" + e.keys()[i] + "=" + q(e.value_at(i).as_string()) + " ";
        std::string args;
        for (const auto& x : a.get_strings("args")) args += " " + q(x);
        const std::string flags = std::string(a.get_bool("terminate_existing", true) ? " --terminate-running-process" : "") +
                                  (a.get_bool("wait_for_debugger") ? " -w" : "");
        if (a.get_bool("console")) {
            Value job = obj({{"action", "start"}, {"name", "simulator " + bundle},
                             {"command", env + "xcrun simctl launch --console-pty" + flags + " " + a.get_string("device", "booted") + " " + q(bundle) + args}});
            ToolResult r = run_job_tool(job, ctx);
            r.content = arr({obj({{"type", "text"}, {"text", text_of(r) + "\nThe app's console output goes to this job (job action=output)."}})});
            return r;
        }
        return run_script(env + "xcrun simctl launch" + flags + " " + dev + " " + q(bundle) + args, ctx, 120);
    }
    if (action == "terminate") { need_bundle(); return run_script("xcrun simctl terminate " + dev + " " + q(bundle), ctx, 60); }
    if (action == "open_url") return run_script("xcrun simctl openurl " + dev + " " + q(a.get_string("url")), ctx, 60);
    if (action == "screenshot") {
        const std::string path = a.get_string("path", "~/.wsm-mcp/screens/sim-" + std::to_string(GetTickCount64()) + ".png");
        return run_script("f=" + gpath(path) + "; mkdir -p \"$(dirname \"$f\")\" && xcrun simctl io " + dev +
                          " screenshot \"$f\" && echo \"saved $f (use screenshot target=simulator to see it)\"", ctx, 60);
    }
    if (action == "record_start") {
        const std::string path = a.get_string("path", "~/.wsm-mcp/recordings/sim-" + std::to_string(GetTickCount64()) + ".mp4");
        Value job = obj({{"action", "start"}, {"name", "simulator recording"},
                         {"command", "mkdir -p \"$(dirname " + gpath(path) + ")\" && exec xcrun simctl io " + dev +
                                         " recordVideo --codec=h264 --force " + gpath(path)}});
        ToolResult r = run_job_tool(job, ctx);
        r.content = arr({obj({{"type", "text"}, {"text", text_of(r) + "\nRecording to " + path +
                                                          ". Stop with simulator action=record_stop and this job id."}})});
        return r;
    }
    if (action == "record_stop") {
        const std::string id = a.get_string("job_id");
        if (id.empty()) throw ToolError("job_id (from record_start) is required");
        return run_job_tool(obj({{"action", "stop"}, {"id", id}, {"signal", "INT"}}), ctx);
    }
    if (action == "location") {
        if (a.get_bool("clear")) return run_script("xcrun simctl location " + dev + " clear", ctx, 60);
        char ll[64];
        std::snprintf(ll, sizeof(ll), "%.6f,%.6f", a.get_number("latitude"), a.get_number("longitude"));
        return run_script("xcrun simctl location " + dev + " set " + ll, ctx, 60);
    }
    if (action == "push") {
        need_bundle();
        const Value payload = a["payload"].is_object() ? a["payload"] : obj({{"aps", obj({{"alert", a.get_string("text", "Test notification")}})}});
        return run_script("f=$(mktemp -t wsmpush).apns; cat > \"$f\"; xcrun simctl push " + dev + " " + q(bundle) + " \"$f\"; r=$?; rm -f \"$f\"; exit $r",
                          ctx, 60, true, 30000, payload.dump());
    }
    if (action == "privacy") {
        const std::string op = a.get_string("operation", "grant");
        if (op != "grant" && op != "revoke" && op != "reset") throw ToolError("operation must be grant, revoke or reset");
        const std::string service = a.get_string("service", "all");
        check_identifier(service, "service");
        return run_script("xcrun simctl privacy " + dev + " " + op + " " + service + (bundle.empty() ? "" : " " + q(bundle)), ctx, 60);
    }
    if (action == "appearance") return run_script("xcrun simctl ui " + dev + " appearance " + q(a.get_string("value", "light")), ctx, 60);
    if (action == "content_size") return run_script("xcrun simctl ui " + dev + " content_size " + q(a.get_string("value", "large")), ctx, 60);
    if (action == "status_bar") {
        if (a.get_bool("clear")) return run_script("xcrun simctl status_bar " + dev + " clear", ctx, 60);
        return run_script("xcrun simctl status_bar " + dev + " override --time " + q(a.get_string("value", "9:41")) +
                          " --dataNetwork wifi --wifiMode active --wifiBars 3 --cellularMode active --cellularBars 4 "
                          "--batteryState charged --batteryLevel 100", ctx, 60);
    }
    if (action == "logs") {
        // A bundle id matches its subsystem and its executable's process name, read from the
        // installed app (a Flutter app's process is "Runner", not the bundle id's last part).
        std::string pred = a.get_string("predicate");
        const std::string process = a.get_string("process");
        if (!process.empty()) check_identifier(process, "process");
        std::string script;
        if (pred.empty() && !bundle.empty()) {
            script = "exe=" + (process.empty() ? "$(plutil -extract CFBundleExecutable raw \"$(xcrun simctl get_app_container " + dev +
                                                     " " + q(bundle) + " app 2>/dev/null)/Info.plist\" 2>/dev/null)"
                                               : q(process)) + "\n"
                     "[ -n \"$exe\" ] || exe=" + q(bundle.substr(bundle.rfind('.') + 1)) + "\n"
                     "pred=\"subsystem == \\\"" + bundle + "\\\" OR process == \\\"$exe\\\"\"\n"
                     "echo \"(filter: $pred)\" >&2\n";
        } else {
            if (pred.empty() && !process.empty()) pred = "process == \"" + process + "\"";
            script = "pred=" + q(pred) + "\n";
        }
        // `log` inside the simulator can't look up the macOS user: a harmless warning.
        script += "set -- --style compact --last " + q(a.get_string("last", "5m")) + "\n"
                  "[ -n \"$pred\" ] && set -- \"$@\" --predicate \"$pred\"\n"
                  "xcrun simctl spawn " + dev + " log show \"$@\" 2> >(grep -v 'getpwuid_r did not find' >&2) | tail -n " +
                  std::to_string(std::clamp<long long>(a.get_int("max_lines", 300), 1, 20000));
        return run_script(script, ctx, 300, true, 60000);
    }
    if (action == "container") {
        need_bundle();
        return run_script("xcrun simctl get_app_container " + dev + " " + q(bundle) + " " + q(a.get_string("container", "app")), ctx, 60);
    }
    if (action == "apps") {
        return run_script("xcrun simctl listapps " + dev + " | plutil -convert json -o - - | "
                          "python3 -c 'import json,sys; d=json.load(sys.stdin); [print(k, \"|\", v.get(\"CFBundleDisplayName\") or v.get(\"CFBundleName\",\"\"), \"|\", v.get(\"ApplicationType\",\"\")) for k,v in sorted(d.items())]' 2>/dev/null"
                          " || xcrun simctl listapps " + dev + " | grep -E 'CFBundleIdentifier|CFBundleName'", ctx, 120, true, 60000);
    }
    if (action == "add_media") {
        std::string files;
        for (const auto& p : a.get_strings("paths")) files += " " + gpath(p);
        if (files.empty()) throw ToolError("paths are required");
        return run_script("xcrun simctl addmedia " + dev + files, ctx, 300);
    }
    if (action == "add_root_cert") return run_script("xcrun simctl keychain " + dev + " add-root-cert " + gpath(a.get_string("path")), ctx, 60);
    if (action == "pasteboard_set") return run_script("xcrun simctl pbcopy " + dev, ctx, 60, true, 30000, a.get_string("text"));
    if (action == "pasteboard_get") return run_script("xcrun simctl pbpaste " + dev, ctx, 60);
    if (action == "simctl") {
        std::string cmd = "xcrun simctl";
        for (const auto& x : a.get_strings("args")) cmd += " " + q(x);
        return run_script(cmd, ctx, std::clamp<double>(a.get_number("timeout_s", 600), 5, 7200));
    }
    throw ToolError("Unknown action: " + action);
}

// =====================================================================================
// physical devices (USB passthrough + devicectl)
// =====================================================================================

static ToolResult tool_device(const Value& a, CallContext& ctx) {
    const std::string action = a.get_string("action", "list");
    if (action == "usb_list" || action == "usb_attach" || action == "usb_detach") {
        if (!wsm::daemon::ensure_service()) throw ToolError("Couldn't start the WSM service.");
        if (action == "usb_list") {
            auto r = wsm::daemon::get("/api/usb/devices", 30000);
            Value v;
            Value::parse(r.body, v);
            return result_with(json_text(v) + "\nAttach one with action=usb_attach (bus, address, product).", v);
        }
        const std::string body = std::to_string(a.get_int("bus")) + " " + std::to_string(a.get_int("address")) + " " +
                                 std::to_string(a.get_int("product")) + (a.contains("vendor") ? " " + std::to_string(a.get_int("vendor")) : "");
        auto r = wsm::daemon::post(action == "usb_attach" ? "/api/usb/attach" : "/api/usb/detach", body, 30000);
        Value v;
        Value::parse(r.body, v);
        if (!v.get_bool("ok")) throw ToolError(v.get_string("error", r.body));
        return ToolResult::text(action == "usb_attach" ? "Attached; the device should appear in macOS in a few seconds (action=list)." : "Detached.");
    }
    const std::string id = a.get_string("device_id");
    auto need_id = [&] { if (id.empty()) throw ToolError("device_id is required (from action=list)"); };
    if (action == "list") return run_script("xcrun devicectl list devices 2>&1; echo; xcrun xctrace list devices 2>/dev/null | head -n 40", ctx, 120);
    if (action == "info") { need_id(); return run_script("xcrun devicectl device info details --device " + q(id), ctx, 120); }
    if (action == "apps") { need_id(); return run_script("xcrun devicectl device info apps --device " + q(id), ctx, 120); }
    if (action == "install") {
        need_id();
        return run_script("xcrun devicectl device install app --device " + q(id) + " " + gpath(a.get_string("app_path")), ctx, 900);
    }
    if (action == "uninstall") {
        need_id();
        return run_script("xcrun devicectl device uninstall app --device " + q(id) + " " + q(a.get_string("bundle_id")), ctx, 300);
    }
    if (action == "launch") {
        need_id();
        std::string args;
        for (const auto& x : a.get_strings("args")) args += " " + q(x);
        return run_script("xcrun devicectl device process launch --device " + q(id) + " --terminate-existing " +
                          q(a.get_string("bundle_id")) + args, ctx, 300);
    }
    if (action == "devicectl") {
        std::string cmd = "xcrun devicectl";
        for (const auto& x : a.get_strings("args")) cmd += " " + q(x);
        return run_script(cmd, ctx, std::clamp<double>(a.get_number("timeout_s", 600), 5, 7200));
    }
    throw ToolError("Unknown action: " + action);
}

// =====================================================================================
// signing
// =====================================================================================

static ToolResult tool_signing(const Value& a, CallContext& ctx) {
    const std::string action = a.get_string("action", "identities");
    const std::string path = a.get_string("path");
    auto need_path = [&] { if (path.empty()) throw ToolError("path is required"); };
    if (action == "identities")
        return run_script(unlock_keychain_script() + "security find-identity -v -p codesigning; echo; "
                          "echo 'All certificates with private keys:'; security find-identity -v | tail -n +1", ctx, 60);
    if (action == "unlock_keychain")
        return run_script(unlock_keychain_script() + "echo 'The login keychain is unlocked for 2 hours.'", ctx, 60);
    if (action == "import_p12") {
        need_path();
        return run_script(unlock_keychain_script() + "security import " + gpath(path) + " -k \"$KC\" -f pkcs12 -P " + q(a.get_string("password")) +
                          " -T /usr/bin/codesign -T /usr/bin/security -T /usr/bin/productbuild -T /usr/bin/productsign || exit 1\n" +
                          partition_list_script() + "security find-identity -v -p codesigning", ctx, 120);
    }
    if (action == "import_certificate") {
        need_path();
        return run_script(unlock_keychain_script() + "security import " + gpath(path) + " -k \"$KC\" || exit 1; echo imported", ctx, 60);
    }
    if (action == "install_wwdr") {
        // Apple's intermediate certificates, needed for development/distribution identities to be valid.
        return run_script(unlock_keychain_script() +
                          "for c in AppleWWDRCAG2 AppleWWDRCAG3 AppleWWDRCAG4 AppleWWDRCAG5 AppleWWDRCAG6 DeveloperIDG2CA; do\n"
                          "  f=$(mktemp -t $c).cer; curl -fsSL \"https://www.apple.com/certificateauthority/$c.cer\" -o \"$f\" && "
                          "security import \"$f\" -k \"$KC\" >/dev/null 2>&1; echo \"$c: $([ -s \"$f\" ] && echo ok || echo failed)\"; rm -f \"$f\"\n"
                          "done\nsecurity find-identity -v -p codesigning", ctx, 300);
    }
    if (action == "install_profile") {
        need_path();
        return run_script(
            "f=" + gpath(path) + "\n"
            "x=$(mktemp -t wsmprof).plist; security cms -D -i \"$f\" > \"$x\" || exit 1\n"
            "u=$(/usr/libexec/PlistBuddy -c 'Print :UUID' \"$x\"); n=$(/usr/libexec/PlistBuddy -c 'Print :Name' \"$x\")\n"
            "for d in \"$HOME/Library/MobileDevice/Provisioning Profiles\" \"$HOME/Library/Developer/Xcode/UserData/Provisioning Profiles\"; do\n"
            "  mkdir -p \"$d\" && cp \"$f\" \"$d/$u.${f##*.}\"; done\n"
            "echo \"installed '$n' ($u)\"; /usr/libexec/PlistBuddy -c 'Print :TeamIdentifier:0' -c 'Print :ExpirationDate' "
            "-c 'Print :Entitlements:application-identifier' \"$x\"; rm -f \"$x\"", ctx, 60);
    }
    if (action == "list_profiles") {
        return run_script(
            "for d in \"$HOME/Library/MobileDevice/Provisioning Profiles\" \"$HOME/Library/Developer/Xcode/UserData/Provisioning Profiles\"; do\n"
            "  for f in \"$d\"/*.mobileprovision \"$d\"/*.provisionprofile; do [ -f \"$f\" ] || continue\n"
            "    x=$(mktemp -t wsmprof).plist; security cms -D -i \"$f\" > \"$x\" 2>/dev/null || continue\n"
            "    p() { /usr/libexec/PlistBuddy -c \"Print :$1\" \"$x\" 2>/dev/null; }\n"
            "    echo \"$(p UUID) | $(p Name) | team $(p TeamIdentifier:0) | $(p Entitlements:application-identifier) | expires $(p ExpirationDate) | "
            "devices $(p ProvisionedDevices | grep -c '^ ') | $f\"; rm -f \"$x\"\n"
            "  done\ndone | sort -u", ctx, 120);
    }
    if (action == "remove_profile") {
        const std::string uuid = a.get_string("uuid");
        check_identifier(uuid, "uuid");
        if (uuid.empty()) throw ToolError("uuid is required");
        return run_script("rm -fv \"$HOME/Library/MobileDevice/Provisioning Profiles/" + uuid + "\".* \"$HOME/Library/Developer/Xcode/UserData/Provisioning Profiles/" +
                          uuid + "\".*", ctx, 60);
    }
    if (action == "codesign") {
        need_path();
        const std::string identity = a.get_string("identity", "-");
        std::string s = identity == "-" ? std::string("KC=\n") : unlock_keychain_script();
        std::string ent;
        if (a["entitlements"].is_object()) {
            s += "E=$(mktemp -t wsment).plist; printf %s " + q(a["entitlements"].dump()) + " > \"$E.json\" && plutil -convert xml1 \"$E.json\" -o \"$E\" || exit 1\n";
            ent = " --entitlements \"$E\"";
        } else if (!a.get_string("entitlements").empty()) {
            ent = " --entitlements " + gpath(a.get_string("entitlements"));
        }
        s += "codesign --force --sign " + q(identity) + ent + (a.get_bool("deep") ? " --deep" : "") +
             (a.get_bool("hardened_runtime") ? " --options runtime" : "") + (a.get_bool("timestamp") ? " --timestamp" : " --timestamp=none") +
             (a.get_bool("preserve_metadata") ? " --preserve-metadata=identifier,entitlements,requirements,flags" : "") +
             " " + gpath(path) + " || exit 1\ncodesign -dvv " + gpath(path) + " 2>&1 | grep -E 'Identifier|Authority|TeamIdentifier|Signature'";
        return run_script(s, ctx, 600);
    }
    if (action == "verify") {
        need_path();
        return run_script("codesign --verify --deep --strict --verbose=2 " + gpath(path) + " 2>&1; echo \"verify exit: $?\"; "
                          "codesign -dvvv " + gpath(path) + " 2>&1 | head -n 30; spctl -a -vv " + gpath(path) + " 2>&1 | head -n 5; true", ctx, 300);
    }
    if (action == "entitlements") {
        need_path();
        return run_script("codesign -d --entitlements - --xml " + gpath(path) + " 2>/dev/null | plutil -p -", ctx, 60);
    }
    if (action == "notarize") {
        need_path();
        std::string creds;
        if (!a.get_string("keychain_profile").empty()) creds = " --keychain-profile " + q(a.get_string("keychain_profile"));
        else creds = " --apple-id " + q(a.get_string("apple_id")) + " --team-id " + q(a.get_string("team_id")) + " --password " + q(a.get_string("password"));
        return run_script("xcrun notarytool submit " + gpath(path) + creds + " --wait && { case " + gpath(path) +
                          " in *.zip) echo 'Staple the app inside the zip, not the zip.';; *) xcrun stapler staple " + gpath(path) + ";; esac; }",
                          ctx, std::clamp<double>(a.get_number("timeout_s", 3600), 60, 4 * 3600));
    }
    throw ToolError("Unknown action: " + action);
}

// =====================================================================================
// system information, logs, processes
// =====================================================================================

static ToolResult tool_system_info(const Value&, CallContext& ctx) {
    const std::string s =
        "echo \"macOS: $(sw_vers -productName) $(sw_vers -productVersion) ($(sw_vers -buildVersion)), $(uname -m)\"\n"
        "echo \"host: $(scutil --get ComputerName 2>/dev/null), user $(whoami), home $HOME, uptime$(uptime | sed 's/.*up/ /; s/,  *[0-9]* user.*//')\"\n"
        "echo \"cpu: $(sysctl -n hw.ncpu) cores, $(sysctl -n machdep.cpu.brand_string 2>/dev/null)\"\n"
        "echo \"memory: $(( $(sysctl -n hw.memsize) / 1048576 )) MB\"\n"
        "df -h / \"$HOME\" | awk 'NR==1 || !seen[$1]++' | sed 's/^/disk: /'\n"
        "echo \"xcode: $(xcode-select -p 2>/dev/null || echo none) $(xcodebuild -version 2>/dev/null | tr '\\n' ' ')\"\n"
        "echo \"swift: $(xcrun swift --version 2>/dev/null | head -n 1)\"\n"
        "echo \"simulator runtimes:\"; xcrun simctl list runtimes 2>/dev/null | tail -n +2 | sed 's/^/  /'\n"
        "echo \"booted simulators: $(xcrun simctl list devices booted 2>/dev/null | grep -c Booted)\"\n"
        "echo \"signing identities: $(security find-identity -v -p codesigning 2>/dev/null | tail -n 1)\"\n"
        "echo \"homebrew: $(command -v brew >/dev/null && brew --version | head -n 1 || echo 'not installed')\"\n"
        "for t in git python3 node ruby pod fastlane xcbeautify; do printf '%s: %s\\n' $t \"$(command -v $t >/dev/null && $t --version 2>&1 | head -n 1 || echo -)\"; done\n"
        "echo \"windows drives: $(ls ~/Windows 2>/dev/null | tr '\\n' ' ')\"\n";
    return run_script(s, ctx, 120);
}

static ToolResult tool_logs(const Value& a, CallContext& ctx) {
    const std::string action = a.get_string("action", "show");
    std::string pred = a.get_string("predicate");
    if (pred.empty()) {
        std::vector<std::string> parts;
        if (!a.get_string("process").empty()) parts.push_back("process == \"" + a.get_string("process") + "\"");
        if (!a.get_string("subsystem").empty()) parts.push_back("subsystem == \"" + a.get_string("subsystem") + "\"");
        if (!a.get_string("contains").empty()) parts.push_back("eventMessage CONTAINS[c] \"" + a.get_string("contains") + "\"");
        for (size_t i = 0; i < parts.size(); ++i) pred += (i ? " AND " : "") + parts[i];
    }
    const std::string level = a.get_string("level");
    const std::string lvl = level == "debug" ? " --debug --info" : level == "info" ? " --info" : "";
    const long long lines = std::clamp<long long>(a.get_int("max_lines", 300), 1, 50000);
    if (action == "show")
        return run_script("log show --style compact" + lvl + " --last " + q(a.get_string("last", "5m")) +
                          (pred.empty() ? "" : " --predicate " + q(pred)) + " | tail -n " + std::to_string(lines), ctx, 600, false, 80000);
    if (action == "stream") {
        Value job = obj({{"action", "start"}, {"name", "log stream"},
                         {"command", "log stream --style compact" + lvl + (pred.empty() ? "" : " --predicate " + q(pred))}});
        return run_job_tool(job, ctx);
    }
    if (action == "crashes") {
        const std::string name = a.get_string("process");
        return run_script("ls -t ~/Library/Logs/DiagnosticReports/*.{ips,crash} /Library/Logs/DiagnosticReports/*.{ips,crash} "
                          "~/Library/Logs/DiagnosticReports/*/*.ips 2>/dev/null" +
                          (name.empty() ? std::string() : " | grep -i " + q(name)) + " | head -n " + std::to_string(std::min<long long>(lines, 200)) +
                          " | while read -r f; do echo \"$(stat -f '%Sm' \"$f\")  $f\"; done", ctx, 60);
    }
    if (action == "crash") {
        const std::string path = a.get_string("path");
        if (path.empty()) throw ToolError("path (from action=crashes) is required");
        // .ips: a JSON header line, then the report; show the human-readable parts first.
        return run_script("f=" + gpath(path) + "; head -c 200000 \"$f\"", ctx, 60, false, 120000);
    }
    throw ToolError("Unknown action: " + action);
}

static ToolResult tool_processes(const Value& a, CallContext& ctx) {
    const std::string action = a.get_string("action", "list");
    if (action == "list") {
        const std::string filter = a.get_string("filter");
        const std::string sort = a.get_string("sort", "cpu") == "memory" ? "-m" : "-r";
        return run_script("ps -axo pid,ppid,user,%cpu,%mem,etime,command " + sort + (filter.empty() ? "" : " | grep -i -- " + q(filter) + " | grep -v 'grep -i'") +
                          " | head -n " + std::to_string(std::clamp<long long>(a.get_int("max", 60), 1, 2000)), ctx, 60, false);
    }
    if (action == "kill") {
        std::string sig = a.get_string("signal", "TERM");
        check_identifier(sig, "signal");
        if (a.contains("pid")) return run_script("kill -" + sig + " " + std::to_string(a.get_int("pid")) + " && echo signalled", ctx, 30, false);
        const std::string name = a.get_string("name");
        if (name.empty()) throw ToolError("pid or name is required");
        return run_script("pkill -" + sig + (a.get_bool("full_command") ? " -f " : " -x ") + q(name) + " && echo signalled || { echo 'No matching process' >&2; exit 1; }", ctx, 30, false);
    }
    if (action == "ports") return run_script("lsof -nP -iTCP -sTCP:LISTEN | awk 'NR==1 || !seen[$2\" \"$9]++'", ctx, 60, false);
    if (action == "tree") return run_script("ps -axo pid,ppid,command | awk 'NR>1' | head -n 400", ctx, 60, false);
    throw ToolError("Unknown action: " + action);
}

// =====================================================================================
// wait_for
// =====================================================================================

static const char* kWaitWindowJxa = R"JXA(
ObjC.import('CoreGraphics');
function run(argv) {
  const a = JSON.parse(argv[0]);
  const end = Date.now() + a.timeout * 1000;
  const lc = (s) => String(s || '').toLowerCase();
  for (;;) {
    const info = ObjC.deepUnwrap(ObjC.castRefToObject($.CGWindowListCopyWindowInfo(1 | 16, 0))) || [];
    const hit = info.find((w) => w.kCGWindowLayer === 0 && (!a.app || lc(w.kCGWindowOwnerName).includes(lc(a.app))) &&
                                 (!a.title || lc(w.kCGWindowName).includes(lc(a.title))));
    if (a.gone ? !hit : !!hit) return JSON.stringify({ met: true, window: hit ? { id: hit.kCGWindowNumber, app: hit.kCGWindowOwnerName, title: hit.kCGWindowName || '' } : null });
    if (Date.now() > end) return JSON.stringify({ met: false });
    delay(a.interval);
  }
}
)JXA";

static ToolResult tool_wait_for(const Value& a, CallContext& ctx) {
    const std::string cond = a.get_string("condition");
    const std::string value = a.get_string("value");
    const double timeout = std::clamp<double>(a.get_number("timeout_s", 120), 1, 4 * 3600);
    const double interval = std::clamp<double>(a.get_number("interval_s", 1), 0.2, 60);
    if (cond == "window" || cond == "window_gone") {
        Value args = obj({{"timeout", timeout}, {"interval", interval}, {"gone", cond == "window_gone"},
                          {"app", a.get_string("app")}, {"title", value}});
        const Value r = jxa_json(kWaitWindowJxa, args, timeout + 30);
        if (!r.get_bool("met")) { ToolResult t = ToolResult::error("Timed out after " + std::to_string(static_cast<int>(timeout)) + " s."); return t; }
        return result_with(cond == "window" ? "The window is there: " + r["window"].dump() : "The window is gone.", r);
    }
    std::string test;
    if (cond == "file_exists") test = "[ -e " + gpath(value) + " ]";
    else if (cond == "file_missing") test = "[ ! -e " + gpath(value) + " ]";
    else if (cond == "process") test = "pgrep -f -- " + q(value) + " >/dev/null";
    else if (cond == "process_gone") test = "! pgrep -f -- " + q(value) + " >/dev/null";
    else if (cond == "port") test = "nc -z 127.0.0.1 " + std::to_string(std::atoi(value.c_str())) + " >/dev/null 2>&1";
    else if (cond == "http") test = "curl -fsS -o /dev/null --max-time 5 " + q(value);
    else if (cond == "command") test = "{ " + value + " ; } >/dev/null 2>&1";
    else if (cond == "file_contains") test = "grep -qE -- " + q(value) + " " + gpath(a.get_string("path")) + " 2>/dev/null";
    else throw ToolError("Unknown condition: " + cond);
    char iv[32];
    std::snprintf(iv, sizeof(iv), "%.2f", interval);
    const std::string script =
        "end=$(( $(date +%s) + " + std::to_string(static_cast<long long>(timeout)) + " ))\n"
        "while :; do if " + test + "; then echo MET; exit 0; fi; [ $(date +%s) -ge $end ] && { echo TIMEOUT; exit 1; }; sleep " + iv + "; done\n";
    GuestOptions o;
    o.ctx = &ctx;
    o.login = cond == "command";
    o.killable = true;
    o.timeout_s = timeout + 60;
    const ProcResult r = guest(script, o);
    if (r.cancelled) return ToolResult::error("Cancelled.");
    if (trim(r.out) == "MET") return ToolResult::text("Condition met: " + cond + (value.empty() ? "" : " " + value));
    return ToolResult::error("Timed out after " + std::to_string(static_cast<int>(timeout)) + " s waiting for " + cond + " " + value);
}

// =====================================================================================
// port forwarding
// =====================================================================================

namespace {
struct Forward {
    HANDLE process = nullptr;
    std::string description;
};
std::mutex g_fwd_mu;
std::map<int, Forward> g_forwards;
int g_next_forward = 1;
} // namespace

static ToolResult tool_port_forward(const Value& a, CallContext& ctx) {
    const std::string action = a.get_string("action", "list");
    std::lock_guard<std::mutex> l(g_fwd_mu);
    for (auto it = g_forwards.begin(); it != g_forwards.end();) {
        if (WaitForSingleObject(it->second.process, 0) == WAIT_OBJECT_0) { CloseHandle(it->second.process); it = g_forwards.erase(it); }
        else ++it;
    }
    if (action == "list") {
        std::string text;
        for (const auto& [id, f] : g_forwards) text += std::to_string(id) + ": " + f.description + "\n";
        return ToolResult::text(text.empty() ? "No port forwards." : text);
    }
    if (action == "stop") {
        const std::string which = a.get_string("id", "all");
        int n = 0;
        for (auto it = g_forwards.begin(); it != g_forwards.end();) {
            if (which == "all" || std::to_string(it->first) == which) {
                TerminateProcess(it->second.process, 0);
                CloseHandle(it->second.process);
                it = g_forwards.erase(it);
                ++n;
            } else ++it;
        }
        return ToolResult::text("Stopped " + std::to_string(n) + " forward(s).");
    }
    if (action == "start") {
        ensure_runtime(&ctx);
        const long long guest_port = a.get_int("guest_port");
        const long long host_port = a.get_int("host_port", guest_port);
        if (guest_port <= 0 || guest_port > 65535 || host_port <= 0 || host_port > 65535) throw ToolError("guest_port (and host_port) must be 1-65535");
        const bool reverse = a.get_string("direction", "to_guest") == "to_host";
        const std::string spec = reverse ? "127.0.0.1:" + std::to_string(guest_port) + ":127.0.0.1:" + std::to_string(host_port)
                                         : "127.0.0.1:" + std::to_string(host_port) + ":127.0.0.1:" + std::to_string(guest_port);
        HANDLE p = spawn_background(guest_ssh_command({"-N", "-o", "ExitOnForwardFailure=yes", reverse ? "-R" : "-L", spec}, ""));
        if (!p) throw ToolError("Couldn't start ssh for the forward");
        if (WaitForSingleObject(p, 2500) == WAIT_OBJECT_0) {
            CloseHandle(p);
            throw ToolError("The forward failed (is the port already in use?)");
        }
        const int id = g_next_forward++;
        const std::string desc = reverse ? "macOS 127.0.0.1:" + std::to_string(guest_port) + " -> Windows 127.0.0.1:" + std::to_string(host_port)
                                         : "Windows 127.0.0.1:" + std::to_string(host_port) + " -> macOS 127.0.0.1:" + std::to_string(guest_port);
        g_forwards[id] = Forward{p, desc};
        return ToolResult::text("Forward " + std::to_string(id) + ": " + desc + " (until stopped or this server exits).");
    }
    throw ToolError("Unknown action: " + action);
}

// =====================================================================================
// packages (Homebrew)
// =====================================================================================

static ToolResult tool_packages(const Value& a, CallContext& ctx) {
    const std::string action = a.get_string("action", "list");
    const double timeout = std::clamp<double>(a.get_number("timeout_s", 3600), 30, 4 * 3600);
    const std::string env = "export HOMEBREW_NO_AUTO_UPDATE=1 HOMEBREW_NO_INSTALL_CLEANUP=1 HOMEBREW_NO_ENV_HINTS=1 NONINTERACTIVE=1\n"
                            "for b in /opt/homebrew/bin/brew /usr/local/bin/brew; do [ -x $b ] && eval \"$($b shellenv)\" && break; done\n";
    if (action == "ensure") {
        return run_script(env +
                          "if command -v brew >/dev/null; then echo \"Homebrew is installed: $(brew --version | head -n 1)\"; exit 0; fi\n"
                          "if ! /bin/bash -c \"$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)\"; then\n"
                          "  [ \"$(uname -m)\" = x86_64 ] && echo 'This macOS runs on an Intel (x86_64) CPU, which current Homebrew no "
                          "longer installs on. Get tools another way: a release binary or .pkg (file_ops action=download, then "
                          "app action=install), pip3 install --user, npm, or a language toolchain installer.' >&2\n"
                          "  exit 1\n"
                          "fi\n"
                          "for b in /opt/homebrew/bin/brew /usr/local/bin/brew; do [ -x $b ] && { grep -q 'brew shellenv' ~/.zprofile 2>/dev/null || "
                          "echo \"eval \\\"\\$($b shellenv)\\\"\" >> ~/.zprofile; eval \"$($b shellenv)\"; break; }; done\n"
                          "brew --version", ctx, timeout);
    }
    std::string names;
    for (const auto& n : a.get_strings("names")) {
        for (char c : n)
            if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_' && c != '.' && c != '@' && c != '/' && c != '+')
                throw ToolError("Invalid package name: " + n);
        names += " " + n;
    }
    const std::string cask = a.get_bool("cask") ? " --cask" : "";
    std::string cmd;
    if (action == "install") cmd = "brew install" + cask + names;
    else if (action == "uninstall") cmd = "brew uninstall" + cask + names;
    else if (action == "upgrade") cmd = "brew upgrade" + cask + names;
    else if (action == "list") cmd = "brew list --versions" + cask + names;
    else if (action == "search") cmd = "brew search" + cask + names;
    else if (action == "info") cmd = "brew info" + cask + names;
    else if (action == "update") cmd = "brew update";
    else if (action == "run") {
        cmd = "brew";
        for (const auto& x : a.get_strings("args")) cmd += " " + q(x);
    } else throw ToolError("Unknown action: " + action);
    if ((action == "install" || action == "uninstall" || action == "search" || action == "info") && names.empty())
        throw ToolError("names is required");
    return run_script(env + "command -v brew >/dev/null || { echo 'Homebrew is not installed: call packages action=ensure first.' >&2; exit 2; }\n" + cmd,
                      ctx, timeout);
}

// =====================================================================================

void register_dev_tools(Server& s) {
    s.add({"xcode", "Xcode builds and tests",
           "Build, test, archive and export with xcodebuild, returning a summary (result, errors, warnings, failing "
           "tests, xcresult summary, last lines) and the path of the full log. Actions: build, test, build_for_testing, "
           "test_without_building, clean, analyze, archive (archive_path), export_archive (archive_path, export_path, "
           "export_options {method: app-store-connect|release-testing|debugging|enterprise|developer-id, teamID, "
           "signingStyle...} or export_options_plist), list (schemes/targets), settings (build settings; keys filters), "
           "destinations, resolve_packages, sdks, version, setup (select the installed Xcode, accept its license, "
           "first-launch tasks; platforms downloads e.g. [\"iOS\"]), custom (only extra_args). Destination: "
           "destination strings, or simulator (device name) and os. code_signing=none builds without signing (fine "
           "for the Simulator). background=true runs it as a job.",
           Schema()
               .str("action", "What to do", true, {"build", "test", "build_for_testing", "test_without_building", "clean", "analyze", "archive",
                                                    "export_archive", "list", "settings", "destinations", "resolve_packages", "sdks", "version", "setup", "custom"})
               .str("project", ".xcodeproj path")
               .str("workspace", ".xcworkspace path")
               .str("scheme", "Scheme")
               .str("target", "Target (without a scheme)")
               .str("configuration", "Debug, Release...")
               .str("sdk", "iphonesimulator, iphoneos, macosx...")
               .strings("destination", "Destination specifiers, e.g. \"platform=iOS Simulator,name=iPhone 16\"")
               .str("simulator", "Simulator device name (makes a destination)")
               .str("os", "With simulator: OS version, e.g. 18.2")
               .str("cwd", "Folder to run in (for a Package.swift, or to find the project)")
               .str("derived_data", "-derivedDataPath")
               .str("result_bundle", "-resultBundlePath (tests get one automatically)")
               .str("test_plan", "Test plan")
               .strings("only_testing", "Target[/Class[/method]] identifiers to run")
               .strings("skip_testing", "Identifiers to skip")
               .boolean("parallel_testing", "Parallel testing on or off")
               .string_map("build_settings", "Build settings, e.g. {\"DEVELOPMENT_TEAM\": \"ABCDE12345\"}")
               .str("code_signing", "auto (default) or none", false, {"auto", "none"})
               .boolean("allow_provisioning_updates", "-allowProvisioningUpdates (needs an Xcode account)")
               .str("archive_path", "archive/export_archive: .xcarchive path")
               .str("export_path", "export_archive: output folder")
               .object("export_options", "export_archive: ExportOptions as JSON")
               .str("export_options_plist", "export_archive: an ExportOptions.plist path")
               .strings("keys", "settings: only these build settings")
               .strings("platforms", "setup: platforms to download, e.g. [\"iOS\"]")
               .strings("extra_args", "More xcodebuild arguments")
               .boolean("include_warnings", "List warnings too")
               .integer("tail_lines", "Last log lines to include (default 25)")
               .boolean("background", "Run as a background job")
               .number("timeout_s", "Seconds (default 3600)"),
           annotations(false, false, false, true), tool_xcode});

    s.add({"simulator", "iOS Simulator",
           "Control iOS/watchOS/tvOS/visionOS simulators (xcrun simctl). device: UDID, name, or 'booted' (default). "
           "Actions: list, runtimes, device_types, create (name, device_type, runtime like \"iOS 18.2\"), delete, boot "
           "(waits until ready; show opens the Simulator app, whose window appears on Windows), shutdown, erase "
           "(device or 'all'), install (app_path of a simulator .app), uninstall, launch (bundle_id, args, env; "
           "console=true streams the app's output into a job), terminate, open_url, screenshot (to a file; use the "
           "screenshot tool with target=simulator to see it), record_start/record_stop (video), location (latitude, "
           "longitude, or clear), push (payload JSON), privacy (operation grant|revoke|reset, service like photos, "
           "camera, location, contacts, microphone, all), appearance (value light|dark), content_size, status_bar "
           "(value = time, or clear), logs (bundle_id/process/predicate, last), container (app|data|groups), apps, "
           "add_media (paths), add_root_cert, pasteboard_set/get, simctl (raw args). "
           "In-app UI, sent straight to the device (no Simulator window or focus needed; coordinates are device points, "
           "which is what screenshot target=simulator returns): tap (x, y; or label/text/id/type to tap an element; "
           "count=2 double-taps), long_press (duration_s), swipe (x, y, to_x, to_y, or direction up|down|left|right "
           "the finger moves, distance), type (text; label/id/type first taps that field; clear empties it first; submit presses return; "
           "non-ASCII goes through the pasteboard), key (return, delete, tab, escape, space or a HID usage), button "
           "(value home|lock|side-button|siri|apple-pay), ui_tree (the accessibility tree: type, label, value, id, "
           "frame; label/text/id/type filter it), tap_element (label/text/id/type, index for the nth match; "
           "matching is case-insensitive substring unless exact), wait_for (an element to appear, or gone=true to "
           "disappear; timeout_s), alert (the iOS alert or sheet showing: value list (default), accept or dismiss, or "
           "label = the button to tap; tapping the prompt also works with tap_element), screen_info (points and scale). screenshot_after returns a screenshot after an "
           "action. These use AXe (GPL-3.0), downloaded to ~/.wsm-mcp/tools/axe on first use. Flutter apps expose "
           "their Semantics labels here. UI tests run with the xcode tool (action=test).",
           Schema()
               .str("action", "What to do", true, {"list", "runtimes", "device_types", "create", "delete", "boot", "shutdown", "erase", "install",
                                                    "uninstall", "launch", "terminate", "open_url", "screenshot", "record_start", "record_stop",
                                                    "location", "push", "privacy", "appearance", "content_size", "status_bar", "logs",
                                                    "container", "apps", "add_media", "add_root_cert", "pasteboard_set", "pasteboard_get", "simctl",
                                                    "tap", "tap_element", "long_press", "swipe", "type", "key", "button", "ui_tree",
                                                    "wait_for", "screen_info", "alert"})
               .str("device", "UDID, name or 'booted' (default)")
               .str("bundle_id", "App bundle id")
               .str("app_path", "install: path of the .app")
               .str("name", "create: device name")
               .str("device_type", "create: e.g. \"iPhone 16\"")
               .str("runtime", "create: e.g. \"iOS 18.2\" (default: newest)")
               .boolean("show", "boot: open the Simulator app (default true)")
               .strings("args", "launch: app arguments; simctl: raw arguments")
               .string_map("env", "launch: environment for the app")
               .boolean("console", "launch: capture the app's console in a job")
               .boolean("terminate_existing", "launch: restart if running (default true)")
               .boolean("wait_for_debugger", "launch: wait for a debugger")
               .str("url", "open_url: the URL")
               .str("path", "screenshot/record_start: output file; add_root_cert: certificate")
               .strings("paths", "add_media: photos/videos")
               .str("job_id", "record_stop: the recording's job id")
               .number("latitude", "location")
               .number("longitude", "location")
               .boolean("clear", "location/status_bar: clear the override")
               .object("payload", "push: APNs payload JSON")
               .str("text", "type: text to type; wait_for/tap_element: same as label; push: alert text; pasteboard_set: text")
               .str("operation", "privacy: grant, revoke or reset")
               .str("service", "privacy: service name")
               .str("value", "appearance/content_size/status_bar value; button: home, lock, side-button, siri, apple-pay; "
                    "alert: list, accept or dismiss")
               .str("container", "container: app, data or groups")
               .str("process", "logs: process name")
               .str("predicate", "logs: NSPredicate filter")
               .str("last", "logs: time span, e.g. 5m, 1h")
               .integer("max_lines", "logs: lines (default 300)")
               .boolean("all", "list: include unavailable devices; ui_tree: include unlabeled elements")
               .number("timeout_s", "boot/simctl/wait_for: seconds")
               .number("x", "tap/long_press/swipe: X in device points")
               .number("y", "tap/long_press/swipe: Y in device points")
               .number("to_x", "swipe: end X")
               .number("to_y", "swipe: end Y")
               .str("units", "tap/swipe: points (default) or pixels (native screenshot pixels)", false, {"points", "pixels"})
               .str("direction", "swipe: up, down, left or right (finger movement)", false, {"up", "down", "left", "right"})
               .number("distance", "swipe with direction: points (default 40% of the screen)")
               .number("duration_s", "swipe/long_press: seconds")
               .integer("count", "tap: taps (2 = double tap); key: presses")
               .str("label", "tap/tap_element/type/ui_tree/wait_for: element label, title or value contains this")
               .str("id", "tap/tap_element/type/ui_tree/wait_for: accessibility identifier (exact)")
               .str("type", "tap_element/ui_tree/wait_for: element type, e.g. Button, TextField, StaticText")
               .boolean("exact", "label/text match exactly")
               .integer("index", "tap_element/type: which match (default 0)")
               .boolean("submit", "type: press return afterwards")
               .boolean("clear", "type: select all and delete first")
               .str("key", "key: return, delete, tab, escape, space or a HID usage number")
               .boolean("gone", "wait_for: wait until it disappears")
               .number("interval_s", "wait_for: seconds between checks (default 0.5)")
               .integer("max_elements", "ui_tree: lines (default 200)")
               .boolean("screenshot_after", "tap/swipe/type/key/button: return a screenshot afterwards")
               .integer("settle_ms", "Wait before that screenshot (default 500)"),
           annotations(false, true, false, false), tool_simulator});

    s.add({"device", "Physical Apple devices",
           "Physical iPhones/iPads: pass a USB device from Windows into macOS (usb_list, usb_attach with bus/address/"
           "product from usb_list, usb_detach), then list (devicectl), info, apps, install (app_path), uninstall, "
           "launch (bundle_id, args), devicectl (raw args).",
           Schema()
               .str("action", "What to do", true, {"usb_list", "usb_attach", "usb_detach", "list", "info", "apps", "install", "uninstall", "launch", "devicectl"})
               .integer("bus", "usb_attach/detach: bus")
               .integer("address", "usb_attach/detach: address")
               .integer("product", "usb_attach/detach: product id")
               .integer("vendor", "usb_attach/detach: vendor id (default Apple)")
               .str("device_id", "Device identifier from list")
               .str("app_path", "install: the .app or .ipa")
               .str("bundle_id", "uninstall/launch: bundle id")
               .strings("args", "launch: arguments; devicectl: raw arguments")
               .number("timeout_s", "devicectl: seconds"),
           annotations(false, true, false, false), tool_device});

    s.add({"signing", "Code signing",
           "Certificates, provisioning profiles and code signing in macOS (the login keychain is unlocked "
           "automatically so codesign works over SSH). Actions: identities, unlock_keychain, import_p12 (path, "
           "password), import_certificate (.cer), install_wwdr (Apple intermediate certificates), install_profile "
           "(.mobileprovision/.provisionprofile), list_profiles, remove_profile (uuid), codesign (path, identity "
           "default '-' = ad hoc, entitlements path or JSON, deep, hardened_runtime, timestamp), verify, "
           "entitlements, notarize (keychain_profile, or apple_id + team_id + password; staples the result).",
           Schema()
               .str("action", "What to do", true, {"identities", "unlock_keychain", "import_p12", "import_certificate", "install_wwdr", "install_profile",
                                                    "list_profiles", "remove_profile", "codesign", "verify", "entitlements", "notarize"})
               .str("path", "The certificate, profile, app or archive")
               .str("password", "import_p12: its password; notarize: app-specific password")
               .str("uuid", "remove_profile: profile UUID")
               .str("identity", "codesign: identity name or SHA-1 (default '-' = ad hoc)")
               .any("entitlements", "codesign: entitlements plist path, or a JSON object")
               .boolean("deep", "codesign: sign nested code")
               .boolean("hardened_runtime", "codesign: --options runtime")
               .boolean("timestamp", "codesign: secure timestamp")
               .boolean("preserve_metadata", "codesign: keep identifier, entitlements, requirements, flags")
               .str("keychain_profile", "notarize: notarytool keychain profile")
               .str("apple_id", "notarize: Apple ID")
               .str("team_id", "notarize: team id")
               .number("timeout_s", "notarize: seconds"),
           annotations(false, true, false, true), tool_signing});

    s.add({"system_info", "macOS system information",
           "macOS version, CPU, memory, disk space, Xcode and Swift versions, simulator runtimes, signing "
           "identities, Homebrew and common developer tools, mounted Windows drives.",
           Schema(), annotations(true, false, true, false), tool_system_info});

    s.add({"logs", "macOS logs",
           "macOS unified logs and crash reports: show (last, e.g. 5m/1h; filter by process, subsystem, contains, or a "
           "predicate; level info|debug), stream (as a background job), crashes (recent crash reports; process "
           "filters), crash (read one).",
           Schema()
               .str("action", "What to do", true, {"show", "stream", "crashes", "crash"})
               .str("last", "show: time span (default 5m)")
               .str("process", "Process name")
               .str("subsystem", "Subsystem, e.g. com.example.app")
               .str("contains", "Message text")
               .str("predicate", "NSPredicate (instead of the filters above)")
               .str("level", "default, info or debug", false, {"default", "info", "debug"})
               .str("path", "crash: report path")
               .integer("max_lines", "Lines (default 300)"),
           annotations(true, false, true, false), tool_logs});

    s.add({"processes", "macOS processes",
           "macOS processes: list (filter, sort cpu|memory, max), kill (pid, or name; full_command matches the whole "
           "command line; signal), ports (listening TCP ports and their processes), tree.",
           Schema()
               .str("action", "What to do", true, {"list", "kill", "ports", "tree"})
               .str("filter", "list: text to match")
               .str("sort", "list: cpu (default) or memory", false, {"cpu", "memory"})
               .integer("max", "list: rows (default 60)")
               .integer("pid", "kill: process id")
               .str("name", "kill: process name")
               .boolean("full_command", "kill: match name against the full command line")
               .str("signal", "kill: TERM (default), KILL, INT, HUP..."),
           annotations(false, true, false, false), tool_processes});

    s.add({"wait_for", "Wait for a condition",
           "Wait until something is true in macOS, checking every interval_s up to timeout_s: file_exists/"
           "file_missing (value = path), file_contains (path, value = regex), process/process_gone (value = command "
           "pattern), port (value = port listening on localhost), http (value = URL answering 2xx/3xx), command "
           "(value = shell command exiting 0), window/window_gone (value = title text, app = app name).",
           Schema()
               .str("condition", "What to wait for", true, {"file_exists", "file_missing", "file_contains", "process", "process_gone", "port",
                                                             "http", "command", "window", "window_gone"})
               .str("value", "Path, pattern, port, URL, command or window title")
               .str("path", "file_contains: the file")
               .str("app", "window: app name")
               .number("timeout_s", "Seconds (default 120)")
               .number("interval_s", "Seconds between checks (default 1)"),
           annotations(true, false, true, false), tool_wait_for});

    s.add({"port_forward", "Port forwarding",
           "Forward TCP ports between Windows and macOS over SSH: to_guest makes a macOS server (guest_port) "
           "reachable on Windows at 127.0.0.1:host_port (e.g. to test a web server from Windows); to_host makes a "
           "Windows service (host_port) reachable in macOS at 127.0.0.1:guest_port. Actions: start, list, stop (id or all).",
           Schema()
               .str("action", "What to do", true, {"start", "list", "stop"})
               .integer("guest_port", "Port in macOS")
               .integer("host_port", "Port on Windows (default: the same)")
               .str("direction", "to_guest (default) or to_host", false, {"to_guest", "to_host"})
               .str("id", "stop: forward id, or all"),
           annotations(false, false, false, false), tool_port_forward});

    s.add({"packages", "Homebrew packages",
           "Install developer tools in macOS with Homebrew: ensure (install Homebrew if missing), install, uninstall, "
           "upgrade, list, search, info (names; cask for apps), update, run (raw brew args). Examples: "
           "names=[\"cocoapods\"], [\"xcbeautify\"], [\"node\"], [\"fastlane\"], [\"swiftlint\"].",
           Schema()
               .str("action", "What to do", true, {"ensure", "install", "uninstall", "upgrade", "list", "search", "info", "update", "run"})
               .strings("names", "Package names")
               .boolean("cask", "Casks (apps) instead of formulae")
               .strings("args", "run: raw brew arguments")
               .number("timeout_s", "Seconds (default 3600)"),
           annotations(false, true, false, true), tool_packages});
}

} // namespace wsm::mcp
