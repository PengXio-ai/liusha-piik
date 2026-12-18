// Off-device tests for the flat JSON reader used by the native bridge.
//
// The reader hands Go payloads to ArkTS and to the capture path, so a decoding
// mistake is silent: a URL with a query string or a log line with "<" simply
// arrives with the escape spelling left in it. These checks pin the Unicode
// escapes encoding/json emits (\u003c, \u003e, \u0026 and surrogate pairs) and
// the flat-value scan around them.
#include "json_field.h"

#include <cstdio>
#include <string>

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& what, const std::string& detail) {
    if (condition) {
        return;
    }
    g_failures++;
    std::printf("FAIL %s: %s\n", what.c_str(), detail.c_str());
}

void CheckText(const std::string& actual, const std::string& expected, const std::string& what) {
    if (actual == expected) {
        return;
    }
    g_failures++;
    std::printf("FAIL %s: expected \"%s\", got \"%s\"\n", what.c_str(), expected.c_str(), actual.c_str());
}

void TestPlainEscapes() {
    std::string value;
    Check(piik::JsonString("{\"v\":\"a\\nb\"}", "v", &value), "newline accepted", "reader refused a valid object");
    CheckText(value, "a\nb", "newline escape");

    Check(piik::JsonString("{\"v\":\"a\\tb\"}", "v", &value), "tab accepted", "reader refused a valid object");
    CheckText(value, "a\tb", "tab escape");

    Check(piik::JsonString("{\"v\":\"a\\\\b\"}", "v", &value), "backslash accepted", "reader refused a valid object");
    CheckText(value, "a\\b", "escaped backslash");

    Check(piik::JsonString("{\"v\":\"a\\\"b\"}", "v", &value), "quote accepted", "reader refused a valid object");
    CheckText(value, "a\"b", "escaped quote");
}

void TestHtmlEscapes() {
    // encoding/json escapes these three by default. Leaving them unexpanded is
    // what turned an activation URL with "&" into a broken address.
    std::string value;
    Check(piik::JsonString("{\"v\":\"a\\u003cb\\u003e\"}", "v", &value), "lt/gt accepted",
          "reader refused a valid object");
    CheckText(value, "a<b>", "\\u003c and \\u003e");

    Check(piik::JsonString("{\"v\":\"?a=1\\u0026b=2\"}", "v", &value), "amp accepted",
          "reader refused a valid object");
    CheckText(value, "?a=1&b=2", "\\u0026");
}

void TestUnicodeEscapes() {
    std::string value;
    // BMP text: the two escapes must become the UTF-8 bytes for 中文.
    Check(piik::JsonString("{\"v\":\"\\u4e2d\\u6587\"}", "v", &value), "bmp accepted",
          "reader refused a valid object");
    CheckText(value, "\xE4\xB8\xAD\xE6\x96\x87", "CJK escapes");

    // A surrogate pair encodes a code point above the BMP (U+1F600).
    Check(piik::JsonString("{\"v\":\"\\ud83d\\ude00\"}", "v", &value), "pair accepted",
          "reader refused a valid object");
    CheckText(value, "\xF0\x9F\x98\x80", "surrogate pair");

    // A lone surrogate cannot be encoded; both sides use U+FFFD for it.
    Check(piik::JsonString("{\"v\":\"\\ud83d\"}", "v", &value), "lone surrogate accepted",
          "reader refused a valid object");
    CheckText(value, "\xEF\xBF\xBD", "lone surrogate -> U+FFFD");

    // A raw UTF-8 value must pass through unchanged.
    Check(piik::JsonString("{\"v\":\"中文\"}", "v", &value), "raw utf8 accepted",
          "reader refused a valid object");
    CheckText(value, "\xE4\xB8\xAD\xE6\x96\x87", "raw UTF-8");
}

void TestTopLevelScan() {
    // A nested object before the key must not stop the scan, and keys inside it
    // must not be mistaken for top-level keys.
    std::string value;
    Check(piik::JsonString("{\"nested\":{\"v\":\"inner\"},\"v\":\"outer\"}", "v", &value), "nested accepted",
          "reader refused a valid object");
    CheckText(value, "outer", "top-level key after nested object");

    int64_t number = 0;
    Check(piik::JsonInt("{\"width\":3120}", "width", &number), "int accepted", "reader refused a valid value");
    Check(number == 3120, "int value", "wrong width");

    bool flag = false;
    Check(piik::JsonBool("{\"picker\":true}", "picker", &flag) && flag, "bool accepted",
          "reader refused a valid bool");
    Check(piik::JsonBool("{\"picker\":false}", "picker", &flag) && !flag, "false accepted",
          "false read as true");

    // Missing keys answer false rather than reading a later value.
    Check(!piik::JsonString("{\"other\":\"x\"}", "v", &value), "missing key rejected", "invented a value");
}
}  // namespace

int main() {
    TestPlainEscapes();
    TestHtmlEscapes();
    TestUnicodeEscapes();
    TestTopLevelScan();

    if (g_failures == 0) {
        std::printf("OK json_field: all assertions passed\n");
        return 0;
    }
    std::printf("FAILED json_field: %d assertion(s)\n", g_failures);
    return 1;
}