#include "json_field.h"

#include <cstdlib>

namespace piik {
namespace {

bool SkipWhitespace(const std::string& text, size_t* index) {
    while (*index < text.size()) {
        const char c = text[*index];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            (*index)++;
            continue;
        }
        break;
    }
    return *index < text.size();
}

bool SkipString(const std::string& text, size_t* index) {
    if (*index >= text.size() || text[*index] != '"') {
        return false;
    }
    (*index)++;
    while (*index < text.size()) {
        if (text[*index] == '\\') {
            *index += 2;
            continue;
        }
        if (text[*index] == '"') {
            (*index)++;
            return true;
        }
        (*index)++;
    }
    return false;
}

// Skips one value so the scan can advance to the next key. Nested containers are
// consumed with a depth counter; strings inside them are skipped wholesale so a
// brace inside a string cannot unbalance the scan.
bool SkipValue(const std::string& text, size_t* index) {
    if (!SkipWhitespace(text, index)) {
        return false;
    }
    const char first = text[*index];
    if (first == '"') {
        return SkipString(text, index);
    }
    if (first == '{' || first == '[') {
        const char open = first;
        const char close = (first == '{') ? '}' : ']';
        int depth = 0;
        while (*index < text.size()) {
            const char c = text[*index];
            if (c == '"') {
                if (!SkipString(text, index)) {
                    return false;
                }
                continue;
            }
            if (c == open) {
                depth++;
                (*index)++;
                continue;
            }
            if (c == close) {
                depth--;
                (*index)++;
                if (depth == 0) {
                    return true;
                }
                continue;
            }
            (*index)++;
        }
        return false;
    }
    const size_t start = *index;
    while (*index < text.size()) {
        const char c = text[*index];
        if (c == ',' || c == '}' || c == ']' || c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            break;
        }
        (*index)++;
    }
    return *index > start;
}

// Finds the value slot for key at the top level of text.
bool FindValue(const std::string& text, const char* key, size_t* valueStart, bool* isString) {
    size_t index = 0;
    if (!SkipWhitespace(text, &index) || text[index] != '{') {
        return false;
    }
    index++;
    while (true) {
        if (!SkipWhitespace(text, &index) || text[index] == '}') {
            return false;
        }
        if (text[index] != '"') {
            return false;
        }
        const size_t nameStart = index;
        if (!SkipString(text, &index)) {
            return false;
        }
        const std::string name = text.substr(nameStart + 1, index - nameStart - 2);
        if (!SkipWhitespace(text, &index) || text[index] != ':') {
            return false;
        }
        index++;
        if (!SkipWhitespace(text, &index)) {
            return false;
        }
        if (name == key) {
            *valueStart = index;
            *isString = text[index] == '"';
            return true;
        }
        if (!SkipValue(text, &index)) {
            return false;
        }
        if (!SkipWhitespace(text, &index)) {
            return false;
        }
        if (text[index] == ',') {
            index++;
            continue;
        }
        return false;
    }
}

void AppendUtf8(uint32_t codePoint, std::string* out) {
    // Lone surrogates and out-of-range code points are not valid UTF-8; Go's
    // encoding/json answers U+FFFD for those, so matching it keeps the text the
    // same on both sides of the bridge.
    if (codePoint > 0x10FFFF || (codePoint >= 0xD800 && codePoint <= 0xDFFF)) {
        codePoint = 0xFFFD;
    }
    if (codePoint <= 0x7F) {
        out->push_back(static_cast<char>(codePoint));
    } else if (codePoint <= 0x7FF) {
        out->push_back(static_cast<char>(0xC0 | (codePoint >> 6)));
        out->push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    } else if (codePoint <= 0xFFFF) {
        out->push_back(static_cast<char>(0xE0 | (codePoint >> 12)));
        out->push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
        out->push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    } else {
        out->push_back(static_cast<char>(0xF0 | (codePoint >> 18)));
        out->push_back(static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F)));
        out->push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
        out->push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    }
}

// Reads the four hex digits of a \uXXXX escape that start at `start`.
bool ReadHex4(const std::string& raw, size_t start, uint32_t* out) {
    if (start + 4 > raw.size()) {
        return false;
    }
    uint32_t value = 0;
    for (size_t i = 0; i < 4; i++) {
        const char c = raw[start + i];
        uint32_t digit = 0;
        if (c >= '0' && c <= '9') {
            digit = static_cast<uint32_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            digit = static_cast<uint32_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            digit = static_cast<uint32_t>(c - 'A' + 10);
        } else {
            return false;
        }
        value = (value << 4) | digit;
    }
    *out = value;
    return true;
}

std::string Unescape(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); i++) {
        if (raw[i] != '\\' || i + 1 >= raw.size()) {
            out.push_back(raw[i]);
            continue;
        }
        const char escaped = raw[++i];
        switch (escaped) {
            case 'n': out.push_back('\n'); break;
            case 't': out.push_back('\t'); break;
            case 'r': out.push_back('\r'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'u': {
                // encoding/json escapes <, > and & as \u003c, \u003e and \u0026,
                // so a payload as ordinary as a URL with a query string arrives
                // escaped. Treating the escape as the literal letter "u" used to
                // turn "?a=1&b=2" into "?a=1u0026b=2".
                uint32_t codePoint = 0;
                if (!ReadHex4(raw, i + 1, &codePoint)) {
                    out.push_back('u');
                    break;
                }
                i += 4;
                // A high surrogate is only meaningful together with the low
                // surrogate that follows it; pairs encode code points above the
                // BMP, which UTF-8 needs four bytes for.
                if (codePoint >= 0xD800 && codePoint <= 0xDBFF && i + 6 < raw.size() &&
                    raw[i + 1] == '\\' && raw[i + 2] == 'u') {
                    uint32_t low = 0;
                    if (ReadHex4(raw, i + 3, &low) && low >= 0xDC00 && low <= 0xDFFF) {
                        codePoint = 0x10000 + ((codePoint - 0xD800) << 10) + (low - 0xDC00);
                        i += 6;
                    }
                }
                AppendUtf8(codePoint, &out);
                break;
            }
            default: out.push_back(escaped); break;
        }
    }
    return out;
}

}  // namespace

bool JsonString(const std::string& json, const char* key, std::string* out) {
    size_t start = 0;
    bool isString = false;
    if (!FindValue(json, key, &start, &isString) || !isString) {
        return false;
    }
    const size_t contentStart = start + 1;
    size_t index = start;
    if (!SkipString(json, &index)) {
        return false;
    }
    *out = Unescape(json.substr(contentStart, index - 1 - contentStart));
    return true;
}

bool JsonInt(const std::string& json, const char* key, int64_t* out) {
    size_t start = 0;
    bool isString = false;
    if (!FindValue(json, key, &start, &isString) || isString) {
        return false;
    }
    char* end = nullptr;
    const long long value = std::strtoll(json.c_str() + start, &end, 10);
    if (end == json.c_str() + start) {
        return false;
    }
    *out = static_cast<int64_t>(value);
    return true;
}

bool JsonBool(const std::string& json, const char* key, bool* out) {
    size_t start = 0;
    bool isString = false;
    if (!FindValue(json, key, &start, &isString)) {
        return false;
    }
    // A quoted "true" is not what encoding/json produces for a Go bool, but
    // accepting it costs nothing and keeps hand-written configs working.
    if (isString) {
        std::string text;
        if (!JsonString(json, key, &text)) {
            return false;
        }
        if (text == "true") {
            *out = true;
            return true;
        }
        if (text == "false") {
            *out = false;
            return true;
        }
        return false;
    }
    if (json.compare(start, 4, "true") == 0) {
        *out = true;
        return true;
    }
    if (json.compare(start, 5, "false") == 0) {
        *out = false;
        return true;
    }
    // Earlier builds emitted an integer flag; keep reading those.
    int64_t number = 0;
    if (JsonInt(json, key, &number)) {
        *out = number != 0;
        return true;
    }
    return false;
}

}  // namespace piik
