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

}  // namespace piik
