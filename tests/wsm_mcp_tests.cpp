// The MCP server's pure parts: JSON, the protocol, key/pointer mapping and images.
#include "wsm/json.hpp"
#include "wsm/mcp_image.hpp"
#include "wsm/mcp_input.hpp"
#include "wsm/mcp_protocol.hpp"

#include <iostream>
#include <string>
#include <vector>

static int failures = 0;
// No #cond: MSVC mis-stringizes raw string literals.
#define CHECK(cond) do { if (!(cond)) { ++failures; std::cerr << "FAIL line " << __LINE__ << "\n"; } } while (0)

using namespace wsm;
using json::Value;

static void test_json() {
    Value v;
    // Escapes as JSON text (not a raw string: MSVC rejects surrogate escapes there).
    const std::string sample = "{\"a\":1,\"b\":[true,false,null,\"x\"],\"c\":{\"d\":-2.5e3},\"e\":\"\\u00e9\\ud83d\\ude00\\n\"}";
    CHECK(Value::parse(sample, v));
    CHECK(v.get_int("a") == 1);
    CHECK(v["b"].size() == 4 && v["b"].at(0).as_bool() && v["b"].at(2).is_null() && v["b"].at(3).str() == "x");
    CHECK(v["c"].get_number("d") == -2500);
    CHECK(v.get_string("e") == "\xC3\xA9\xF0\x9F\x98\x80\n");
    CHECK(v["missing"].is_null() && v["missing"]["deeper"].is_null());
    Value back;
    CHECK(Value::parse(v.dump(), back) && back.dump() == v.dump());
    CHECK(Value(3).dump() == "3" && Value(0.5).dump() == "0.5" && Value("a\"b\\").dump() == R"("a\"b\\")");
    CHECK(Value(std::string("\x01")).dump() == "\"\\u0001\"");
    CHECK(!Value::parse("{\"a\":}", v) && !Value::parse("[1,]", v) && !Value::parse("", v) && !Value::parse("{} x", v));
    // Order kept, set replaces.
    Value o = json::obj({{"z", 1}, {"a", 2}});
    o.set("z", 3);
    CHECK(o.dump() == R"({"z":3,"a":2})");
    // Invalid UTF-8 never reaches the output.
    CHECK(json::sanitize_utf8("ok\xFFok") == "ok\xEF\xBF\xBDok");
    CHECK(json::sanitize_utf8("\xC3\xA9") == "\xC3\xA9");
    CHECK(json::sanitize_utf8("\xC0\x80") == "\xEF\xBF\xBD\xEF\xBF\xBD");   // overlong
    // Argument readers
    Value args;
    Value::parse(R"({"n":"42","b":"true","list":["a","b"],"one":"x"})", args);
    CHECK(args.get_int("n") == 42 && args.get_bool("b") && args.get_strings("list").size() == 2 && args.get_strings("one").size() == 1);
}

static void test_protocol() {
    mcp::Server s("wsm", "1.0", "hello");
    std::vector<std::string> out;
    s.set_sink([&](const std::string& l) { out.push_back(l); });
    s.add({"echo", "Echo", "Echoes", mcp::Schema().str("text", "t", true), Value(),
           [](const Value& a, mcp::CallContext& ctx) {
               ctx.report("working");
               if (a.get_string("text") == "fail") throw mcp::ToolError("failed on purpose");
               return mcp::ToolResult::text(a.get_string("text"));
           }});
    auto last = [&] { Value v; Value::parse(out.back(), v); return v; };

    s.handle_line(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26","capabilities":{}}})");
    CHECK(last()["result"].get_string("protocolVersion") == "2025-03-26");
    CHECK(last()["result"]["serverInfo"].get_string("name") == "wsm");
    CHECK(last()["result"].get_string("instructions") == "hello");
    s.handle_line(R"({"jsonrpc":"2.0","id":2,"method":"initialize","params":{"protocolVersion":"1999-01-01"}})");
    CHECK(last()["result"].get_string("protocolVersion") == mcp::kLatestProtocol);

    const size_t before = out.size();
    s.handle_line(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
    CHECK(out.size() == before);   // notifications get no reply

    s.handle_line(R"({"jsonrpc":"2.0","id":"p","method":"ping"})");
    CHECK(last().get_string("id") == "p" && last()["result"].is_object());

    s.handle_line(R"({"jsonrpc":"2.0","id":3,"method":"tools/list"})");
    const Value tools = last()["result"]["tools"];
    CHECK(tools.size() == 1 && tools.at(0).get_string("name") == "echo");
    CHECK(tools.at(0)["inputSchema"]["required"].at(0).str() == "text");

    s.handle_line(R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"echo","arguments":{"text":"hi"}}})");
    CHECK(last()["result"]["content"].at(0).get_string("text") == "hi");
    CHECK(!last()["result"].contains("isError"));

    s.handle_line(R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"echo","arguments":{}}})");
    CHECK(last()["result"].get_bool("isError"));
    CHECK(last()["result"]["content"].at(0).get_string("text").find("text") != std::string::npos);

    s.handle_line(R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"echo","arguments":{"text":"fail"}}})");
    CHECK(last()["result"].get_bool("isError") && last()["result"]["content"].at(0).get_string("text") == "failed on purpose");

    s.handle_line(R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"nope"}})");
    CHECK(last()["error"].get_int("code") == -32602);

    s.handle_line(R"({"jsonrpc":"2.0","id":8,"method":"no/such"})");
    CHECK(last()["error"].get_int("code") == -32601);

    s.handle_line("{not json");
    CHECK(last()["error"].get_int("code") == -32700);

    // Progress notifications go out before the result when a token is given.
    const size_t n = out.size();
    s.handle_line(R"({"jsonrpc":"2.0","id":9,"method":"tools/call","params":{"name":"echo","arguments":{"text":"x"},"_meta":{"progressToken":"tok"}}})");
    CHECK(out.size() == n + 2);
    Value prog;
    Value::parse(out[n], prog);
    CHECK(prog.get_string("method") == "notifications/progress" && prog["params"].get_string("progressToken") == "tok" &&
          prog["params"].get_string("message") == "working");

    // Async calls finish and can be waited for.
    s.set_async(true);
    s.handle_line(R"({"jsonrpc":"2.0","id":10,"method":"tools/call","params":{"name":"echo","arguments":{"text":"async"}}})");
    s.wait_idle();
    CHECK(last().get_int("id") == 10 && last()["result"]["content"].at(0).get_string("text") == "async");
}

static void test_input() {
    using namespace mcp::input;
    std::vector<std::string> q;
    std::string err;
    CHECK(parse_combo("cmd+s", q, err) && q == std::vector<std::string>({"meta_l", "s"}));
    CHECK(parse_combo("Cmd + Shift + T", q, err) && q == std::vector<std::string>({"meta_l", "shift", "t"}));
    CHECK(parse_combo("ctrl+?", q, err) && q == std::vector<std::string>({"ctrl", "shift", "slash"}));
    CHECK(parse_combo("cmd++", q, err) && q == std::vector<std::string>({"meta_l", "shift", "equal"}));
    CHECK(parse_combo("return", q, err) && q == std::vector<std::string>({"ret"}));
    CHECK(parse_combo("delete", q, err) && q == std::vector<std::string>({"backspace"}));
    CHECK(parse_combo("f12", q, err) && q == std::vector<std::string>({"f12"}));
    CHECK(parse_combo("A", q, err) && q == std::vector<std::string>({"shift", "a"}));
    CHECK(parse_combo(" ", q, err) && q == std::vector<std::string>({"spc"}));
    CHECK(!parse_combo("cmd+banana", q, err) && err.find("banana") != std::string::npos);
    CHECK(!parse_combo("f99", q, err));
    CHECK(typeable("Hello, World! ~`{}") && !typeable("caf\xC3\xA9"));
    CHECK(to_abs(0, 1920) == 0 && to_abs(1919, 1920) == 32767 && to_abs(5000, 1920) == 32767 && to_abs(-5, 1920) == 0);
    ShotFrame f{2000, 1000, 100, 50, 1000, 500, 500, 250};
    double x = 0, y = 0;
    screenshot_to_screen(f, 250, 125, x, y);
    CHECK(x == 600 && y == 300);
    screenshot_to_screen(ShotFrame{}, 7, 9, x, y);
    CHECK(x == 7 && y == 9);
}

static void test_images() {
    using namespace mcp::image;
    std::string b;
    for (const std::string s : {"", "f", "fo", "foo", "foob", "fooba", "foobar"}) CHECK(base64_decode(base64_encode(s), b) && b == s);
    CHECK(base64_encode("foobar") == "Zm9vYmFy");
    CHECK(base64_decode("Zm9v\nYmFy", b) && b == "foobar");

    int w = 0, h = 0;
    fit(2560, 1600, 1280, 1280, w, h);
    CHECK(w == 1280 && h == 800);
    fit(800, 600, 1280, 1280, w, h);
    CHECK(w == 800 && h == 600);
    fit(1000, 3000, 0, 1500, w, h);
    CHECK(w == 500 && h == 1500);

    Image img;
    img.width = 4; img.height = 2;
    img.bgr.assign(4 * 2 * 3, 0);
    for (int i = 0; i < 8; ++i) img.bgr[i * 3 + 2] = static_cast<uint8_t>(i * 30);   // red ramp
    const Image c = crop(img, 1, 1, 2, 5);
    CHECK(c.width == 2 && c.height == 1 && c.bgr[2] == 150 && c.bgr[5] == 180);
    const Image s = scale(img, 2, 1);
    CHECK(s.width == 2 && s.height == 1 && s.bgr[2] == (0 + 30 + 120 + 150) / 4);

    // PNG round trip through Windows Imaging Component (lossless).
    std::string png, err;
    CHECK(encode(img, "png", 90, png, err));
    CHECK(png.size() > 8 && png.compare(1, 3, "PNG") == 0);
    Image back;
    CHECK(decode(png, back, err) && back.width == 4 && back.height == 2 && back.bgr == img.bgr);
    std::string jpg;
    CHECK(encode(img, "jpeg", 80, jpg, err) && static_cast<unsigned char>(jpg[0]) == 0xFF && static_cast<unsigned char>(jpg[1]) == 0xD8);
    CHECK(!decode("not an image", back, err));
}

int main() {
    test_json();
    test_protocol();
    test_input();
    test_images();
    if (failures) { std::cerr << failures << " check(s) failed\n"; return 1; }
    std::cout << "MCP: all checks passed.\n";
    return 0;
}
