// mcp_jobs.hpp: parsing what the job scripts print in macOS, and the Monitor's answers.
#include "wsm/mcp_jobs.hpp"

#include <iostream>

using namespace wsm::mcp_jobs;
using wsm::json::Value;

static int failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) { std::cerr << "FAIL line " << __LINE__ << ": " #cond "\n"; ++failures; } \
    } while (0)

static Value parsed(const std::string& text) {
    Value v;
    Value::parse(text, v);
    return v;
}

int main() {
    // ids
    CHECK(valid_id("j20261209-161702-2882"));
    CHECK(!valid_id(""));
    CHECK(!valid_id("../x"));
    CHECK(!valid_id("a b"));

    // base64 both ways, with the line breaks macOS may add
    for (const std::string s : {"", "a", "ab", "abc", "abcd", "h\xC3\xA9llo\nworld\t'\"$x"})
        CHECK(b64_decode(b64_encode(s)) == s);
    CHECK(b64_decode("aGVs\nbG8=") == "hello");

    // the list: state, metadata (once), sizes, end time; newest first; removed jobs leave the cache
    std::map<std::string, Job> cache;
    long long now = 0;
    const std::string out1 =
        "N\t1796809009\n"
        "J\tj1\texited\t0\n"
        "M\tj1\t100\t0\t" + b64_encode("clone") + "\t" + b64_encode("~/src") + "\t\t" + b64_encode("git clone x\nline 2") + "\n"
        "J\tj2\trunning\t\n"
        "M\tj2\t200\t1\t\t\t" + b64_encode("bash") + "\t" + b64_encode("flutter build ios") + "\n"
        "J\tj3\tlost\t\n"
        "S\tj1/output.log\t6613\t150\n"
        "S\tj2/output.log\t3912\t250\n"
        "S\tj1/exit\t2\t160\n";
    auto jobs = parse_list(out1, cache, now);
    CHECK(now == 1796809009);
    CHECK(jobs.size() == 3);
    CHECK(jobs[0].id == "j2" && jobs[1].id == "j1" && jobs[2].id == "j3");
    CHECK(jobs[0].state == "running" && !jobs[0].has_exit && jobs[0].sudo && jobs[0].shell == "bash");
    CHECK(jobs[0].output_size == 3912 && jobs[0].ended == 0);
    CHECK(jobs[1].state == "exited" && jobs[1].has_exit && jobs[1].exit_code == 0);
    CHECK(jobs[1].ended == 160 && jobs[1].started == 100 && jobs[1].output_size == 6613);
    CHECK(jobs[1].name == "clone" && jobs[1].cwd == "~/src" && jobs[1].command == "git clone x\nline 2");
    CHECK(!jobs[2].has_meta);

    // The next poll sends no metadata for known jobs; j2 finished with 143, j3 was removed.
    const std::string out2 =
        "N\t1796809020\n"
        "J\tj1\texited\t0\n"
        "J\tj2\texited\t143\n"
        "S\tj2/output.log\t4000\t300\n"
        "S\tj2/exit\t2\t301\n";
    jobs = parse_list(out2, cache, now);
    CHECK(jobs.size() == 2);
    CHECK(cache.count("j3") == 0);
    CHECK(jobs[0].id == "j2" && jobs[0].exit_code == 143 && jobs[0].ended == 301 && jobs[0].command == "flutter build ios");
    CHECK(jobs[1].command == "git clone x\nline 2");
    const Value j = job_json(jobs[0]);
    CHECK(j.get_string("state") == "exited" && j.get_int("exit_code") == 143 && j.get_bool("sudo"));
    CHECK(!job_json(jobs[1]).get_bool("sudo") && job_json(jobs[1]).get_string("shell") == "zsh");

    // output: a running job's half character waits for the next read; a finished job's doesn't
    int status = 0;
    Value o = parse_output("j2", "running\n10\n0\nh\xC3\xA9llo \xE2\x82", status);
    CHECK(status == 200 && o.get_bool("ok"));
    CHECK(o.get_string("output") == "h\xC3\xA9llo ");
    CHECK(o.get_int("next_offset") == 7 && o.get_int("output_size") == 10);
    o = parse_output("j2", "exited 1\n5\n0\nabc\xE2\x82", status);
    CHECK(o.get_int("exit_code") == 1 && o.get_int("next_offset") == 5);
    CHECK(o.get_string("output") == "abc\xEF\xBF\xBD\xEF\xBF\xBD");
    o = parse_output("j2", "exited 0\n100\n40\nmore", status);   // the read stopped at max: keep going
    CHECK(o.get_int("offset") == 40 && o.get_int("next_offset") == 44);
    o = parse_output("j9", "nojob\n", status);
    CHECK(status == 404 && !o.get_bool("ok"));
    o = parse_output("j9", "", status);
    CHECK(status == 502);
    CHECK(incomplete_utf8_tail("abc") == 0);
    CHECK(incomplete_utf8_tail("\xC3\xA9") == 0);
    CHECK(incomplete_utf8_tail("x\xF0\x9F\x98") == 3);

    // signals
    std::string sig = "sigint";
    CHECK(valid_signal(sig) && sig == "INT");
    sig = "STOP";
    CHECK(!valid_signal(sig));

    // The Monitor: no Mac, no commands; the runner sees the scripts; invalid ids never reach it.
    int calls = 0;
    std::string reply;
    Monitor m([&](const std::string&, std::string& out, uint32_t) { ++calls; out = reply; return 0; },
              [&](const std::string&, std::string& out, uint32_t) { ++calls; out = "stopped\n"; return 0; });
    Value l = parsed(m.list(false, "paused"));
    CHECK(calls == 0 && l.get_bool("ok") && !l.get_bool("live") && l["jobs"].size() == 0 && l.get_string("runtime") == "paused");
    reply = out1;
    l = parsed(m.list(true, "running"));
    CHECK(calls == 1 && l.get_bool("live") && l.get_int("running") == 1 && l["jobs"].size() == 3);
    l = parsed(m.list(true, "running"));          // within 800 ms: the cached list
    CHECK(calls == 1 && l["jobs"].size() == 3);
    l = parsed(m.list(false, "paused"));          // asleep: the last list, not live
    CHECK(calls == 1 && !l.get_bool("live") && l["jobs"].size() == 3);
    status = 0;
    CHECK(!parsed(m.output(true, "../etc", 0, 100, status)).get_bool("ok") && status == 400 && calls == 1);
    CHECK(!parsed(m.output(false, "j1", 0, 100, status)).get_bool("ok") && status == 503 && calls == 1);
    reply = "exited 0\n3\n0\nabc";
    o = parsed(m.output(true, "j1", 0, 100, status));
    CHECK(status == 200 && o.get_string("output") == "abc" && calls == 2);
    CHECK(parsed(m.stop(true, "j2", "INT", true, status)).get_string("result") == "stopped" && status == 200);
    CHECK(!parsed(m.stop(true, "j2", "STOP", true, status)).get_bool("ok") && status == 400);
    reply = "running\n";
    CHECK(!parsed(m.remove(true, "j2", status)).get_bool("ok") && status == 409);
    reply = "removed 2\n";
    o = parsed(m.remove(true, "finished", status));
    CHECK(status == 200 && o.get_int("removed") == 2);

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "mcp_jobs: all passed\n";
    return 0;
}
