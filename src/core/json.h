#pragma once
// Minimal JSON reader for the UUP API.
//
// Deliberately not a general library: it parses objects, arrays, strings,
// numbers, booleans and null, keeps object key order, and never allocates more
// than the document itself. The API responses are a few hundred KB at most.
#include <string>
#include <utility>
#include <vector>

namespace winter::json {

class Value {
public:
    enum class Kind { Null, Bool, Number, String, Array, Object };

    Kind kind = Kind::Null;
    bool boolean = false;
    double number = 0.0;
    std::string str;
    std::vector<Value> array;
    std::vector<std::pair<std::string, Value>> object;

    bool IsObject() const { return kind == Kind::Object; }
    bool IsArray() const { return kind == Kind::Array; }
    bool IsString() const { return kind == Kind::String; }

    const Value* Get(const char* key) const;
    // String member, or empty when absent/not a string.
    std::string Str(const char* key) const;
    // Numeric member; also accepts a numeric string, which the API mixes in.
    long long Num(const char* key) const;
};

// Returns false on malformed input; `out` is then untouched.
bool Parse(const std::string& text, Value& out);

}  // namespace winter::json
