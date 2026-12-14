// Minimal JSON DOM parser (internal to marble_core). Written for this project;
// no third-party code. Handles the full JSON grammar (RFC 8259) except that \u escapes
// outside the BMP are passed through as their UTF-8 encoding pairwise (adequate for names).
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace marble {
namespace json {

enum class Type { Null, Bool, Number, String, Array, Object };

struct Value {
    Type type = Type::Null;
    bool b = false;
    double num = 0;
    std::string str;
    std::vector<Value> arr;
    std::vector<std::pair<std::string, Value>> obj;   // insertion order kept

    const Value *get(const char *key) const;          // object member or nullptr
    const char *type_name() const;
};

// Returns false and fills err ("line L, column C: message") on a syntax error.
bool parse(const char *text, size_t len, Value &out, std::string &err);

// Writes a double with enough precision to round-trip a float.
std::string number_to_string(double v);
std::string quote(const std::string &s);

}  // namespace json
}  // namespace marble
