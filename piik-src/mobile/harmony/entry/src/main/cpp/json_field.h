// Minimal reader for the flat JSON objects emitted by mobile/harmonycore.
//
// The runtime only emits objects whose top-level values are strings, integers or
// nested JSON in a string, so a full parser would be dead weight in the capture
// hot path. Keys are matched at the top level only, and string values are
// unescaped the way encoding/json writes them.
#ifndef PIIK_JSON_FIELD_H
#define PIIK_JSON_FIELD_H

#include <cstdint>
#include <string>

namespace piik {

bool JsonString(const std::string& json, const char* key, std::string* out);
bool JsonInt(const std::string& json, const char* key, int64_t* out);

}  // namespace piik

#endif  // PIIK_JSON_FIELD_H
