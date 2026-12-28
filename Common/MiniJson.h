// MiniJson.h - tiny dependency-free JSON value/parser/serializer (C++17).
// Shared by the IOT Manager (MFC) and the cross-platform IOT Client.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <utility>
#include <vector>

// mj = "mini JSON".
namespace mj {

// A JSON value of any type (null, bool, number, string, array, object). Copyable value semantics:
// copies are deep. All numbers are stored as double, so integers beyond 2^53 lose precision.
// Accessors are lenient: reading a missing key or the wrong type returns a default instead of throwing.
// Not thread-safe for concurrent modification; concurrent const reads are fine.
class Value {
public:
	// The kind of value currently held; selects which of the b_/n_/s_/a_/o_ members is meaningful.
	//   Null   - JSON null (also the default-constructed state)
	//   Bool   - true / false, stored in b_
	//   Number - any JSON number, stored as double in n_
	//   String - UTF-8 text, stored in s_
	//   Array  - ordered list, stored in a_
	//   Object - key/value map, stored in o_
	enum class Type { Null, Bool, Number, String, Array, Object };
	using Array = std::vector<Value>;              // JSON array storage
	using Object = std::map<std::string, Value>;   // JSON object storage; keys sorted, so dump() order is alphabetical

	// Implicit constructors so C++ values convert naturally, e.g. obj["x"] = 5; obj["s"] = "text";
	Value() = default;                                   // null
	Value(std::nullptr_t) {}                             // null
	Value(bool b) : t_(Type::Bool), b_(b) {}
	Value(int v) : t_(Type::Number), n_(v) {}
	Value(unsigned v) : t_(Type::Number), n_(v) {}
	// 64-bit integers are converted to double (exact only up to 2^53).
	Value(long v) : t_(Type::Number), n_(static_cast<double>(v)) {}
	Value(long long v) : t_(Type::Number), n_(static_cast<double>(v)) {}
	Value(unsigned long long v) : t_(Type::Number), n_(static_cast<double>(v)) {}
	Value(double v) : t_(Type::Number), n_(v) {}
	Value(const char* s) : t_(Type::String), s_(s ? s : "") {}   // nullptr becomes ""
	Value(std::string s) : t_(Type::String), s_(std::move(s)) {}
	Value(Array a) : t_(Type::Array), a_(std::move(a)) {}
	Value(Object o) : t_(Type::Object), o_(std::move(o)) {}

	// Factory helpers for an empty [] / {} (a default Value is null, not an empty container).
	static Value MakeArray() { return Value(Array{}); }
	static Value MakeObject() { return Value(Object{}); }

	// Type queries.
	Type type() const { return t_; }
	bool isNull() const { return t_ == Type::Null; }
	bool isBool() const { return t_ == Type::Bool; }
	bool isNumber() const { return t_ == Type::Number; }
	bool isString() const { return t_ == Type::String; }
	bool isArray() const { return t_ == Type::Array; }
	bool isObject() const { return t_ == Type::Object; }

	// Returns the value as text: strings as-is, numbers formatted (see NumberToString), bools as
	// "true"/"false". Null, arrays and objects return def.
	std::string asString(const std::string& def = std::string()) const {
		switch (t_) {
		case Type::String: return s_;
		case Type::Number: return NumberToString(n_);
		case Type::Bool: return b_ ? "true" : "false";
		default: return def;
		}
	}
	// Returns the value as a number: numbers as-is, bools as 1/0, strings only if the whole string parses
	// as a number (e.g. "22.5"). Everything else returns def.
	double asDouble(double def = 0.0) const {
		if (t_ == Type::Number) return n_;
		if (t_ == Type::Bool) return b_ ? 1.0 : 0.0;
		if (t_ == Type::String && !s_.empty()) {
			char* end = nullptr;
			double v = std::strtod(s_.c_str(), &end);
			if (end && *end == '\0') return v;
		}
		return def;
	}
	// Like asDouble() but truncated toward zero to an integer. Returns def for null/array/object and for
	// non-numeric strings. Out-of-range doubles give an unspecified result.
	long long asInt(long long def = 0) const {
		if (t_ == Type::Number || t_ == Type::String || t_ == Type::Bool) {
			double d = asDouble(static_cast<double>(def));
			return static_cast<long long>(d);
		}
		return def;
	}
	// Returns the value as a bool: bools as-is, numbers != 0, strings "1"/"true"/"yes" (case-sensitive;
	// any other string is false). Null, arrays and objects return def.
	bool asBool(bool def = false) const {
		if (t_ == Type::Bool) return b_;
		if (t_ == Type::Number) return n_ != 0.0;
		if (t_ == Type::String) return s_ == "1" || s_ == "true" || s_ == "yes";
		return def;
	}

	// Read-only member lookup. Returns a shared static null Value if this is not an object or the key is
	// missing, so lookups can be chained safely: v["a"]["b"].asInt().
	const Value& operator[](const std::string& key) const {
		if (t_ == Type::Object) {
			auto it = o_.find(key);
			if (it != o_.end()) return it->second;
		}
		return Null();
	}
	// Mutable member access, creating the key (as null) if missing. Side effect: if this value is not
	// an object it is REPLACED by an empty object first, discarding the previous content.
	// Note: on a non-const Value, v["k"] picks this overload, so reading can also modify v.
	Value& operator[](const std::string& key) {
		if (t_ != Type::Object) { *this = MakeObject(); }
		return o_[key];
	}
	// Array element i, or the shared static null Value if this is not an array or i is out of range.
	const Value& at(size_t i) const {
		if (t_ == Type::Array && i < a_.size()) return a_[i];
		return Null();
	}
	// True if this is an object containing key (even if its value is null).
	bool has(const std::string& key) const {
		return t_ == Type::Object && o_.find(key) != o_.end();
	}
	// Number of elements (array) or members (object); 0 for all other types.
	size_t size() const {
		if (t_ == Type::Array) return a_.size();
		if (t_ == Type::Object) return o_.size();
		return 0;
	}
	// Appends v to the array. Side effect: if this value is not an array it is REPLACED by an empty
	// array first (so pushing onto a default/null Value creates the array).
	void push(Value v) {
		if (t_ != Type::Array) { *this = MakeArray(); }
		a_.push_back(std::move(v));
	}
	// Array elements for range-for loops; an empty array if this is not an array.
	const Array& items() const { static const Array empty; return t_ == Type::Array ? a_ : empty; }
	// Object members (sorted by key) for iteration; an empty map if this is not an object.
	const Object& members() const { static const Object empty; return t_ == Type::Object ? o_ : empty; }

	// Serializes to compact JSON text (no whitespace, object keys in sorted order). Non-ASCII bytes are
	// written as raw UTF-8; non-finite numbers (NaN/inf) become null.
	std::string dump() const {
		std::string out;
		DumpTo(out);
		return out;
	}

	// Parses JSON text (RFC 8259, strict: no comments or trailing commas, max nesting depth 64).
	//   text : the complete JSON document (UTF-8). Leading/trailing whitespace is allowed.
	//   out  : receives the parsed value on success; may be partially overwritten on failure.
	//   err  : optional; receives a short error message with the byte offset on failure.
	// Returns true on success. Never throws (apart from std::bad_alloc).
	static bool parse(const std::string& text, Value& out, std::string* err = nullptr) {
		Parser p{ text.data(), text.data() + text.size(), 0 };   // cursor over the whole input
		p.ws();
		if (!p.value(out, 0)) {
			if (err) *err = "invalid JSON near offset " + std::to_string(p.cur - text.data());
			return false;
		}
		// Only whitespace may follow the top-level value.
		p.ws();
		if (p.cur != p.end) {
			if (err) *err = "trailing characters after JSON";
			return false;
		}
		return true;
	}

private:
	// Shared immutable null returned by const lookups that find nothing (thread-safe static init).
	static const Value& Null() { static const Value n; return n; }

	// Formats a number for JSON output. NaN/inf -> "null" (JSON has no such values); whole numbers
	// below 1e15 print without a decimal point ("42" not "42.0"); others use the shortest %g form
	// (15-17 significant digits) that parses back to exactly the same double.
	static std::string NumberToString(double v) {
		if (!std::isfinite(v)) return "null";
		char buf[64];   // formatted output; 64 is ample for any %lld or %.17g result
		// 1e15 keeps the value well inside the exactly-representable integer range of double/long long.
		if (std::fabs(v) < 1e15 && v == std::floor(v)) {
			std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(v));
			return buf;
		}
		// shortest representation that round-trips (22.61 instead of 22.609999999999999)
		for (int precision = 15; precision <= 17; ++precision) {
			std::snprintf(buf, sizeof(buf), "%.*g", precision, v);
			if (std::strtod(buf, nullptr) == v) break;
		}
		return buf;
	}

	// Appends s to out as a quoted JSON string literal, escaping quotes, backslashes and control
	// characters (< 0x20, as short escapes or \u00XX). Bytes >= 0x80 are copied unchanged (raw UTF-8).
	static void EscapeTo(std::string& out, const std::string& s) {
		out += '"';
		for (unsigned char c : s) {
			switch (c) {
			case '"': out += "\\\""; break;
			case '\\': out += "\\\\"; break;
			case '\b': out += "\\b"; break;
			case '\f': out += "\\f"; break;
			case '\n': out += "\\n"; break;
			case '\r': out += "\\r"; break;
			case '\t': out += "\\t"; break;
			default:
				if (c < 0x20) {
					char buf[8];   // holds "\u00XX" plus terminator
					std::snprintf(buf, sizeof(buf), "\\u%04x", c);
					out += buf;
				} else {
					out += static_cast<char>(c);
				}
			}
		}
		out += '"';
	}

	// Recursively appends the compact JSON form of this value to out (used by dump()).
	void DumpTo(std::string& out) const {
		switch (t_) {
		case Type::Null: out += "null"; break;
		case Type::Bool: out += b_ ? "true" : "false"; break;
		case Type::Number: out += NumberToString(n_); break;
		case Type::String: EscapeTo(out, s_); break;
		case Type::Array: {
			out += '[';
			bool first = true;   // no comma before the first element
			for (const auto& v : a_) {
				if (!first) out += ',';
				first = false;
				v.DumpTo(out);
			}
			out += ']';
			break;
		}
		case Type::Object: {
			out += '{';
			bool first = true;   // no comma before the first member
			for (const auto& kv : o_) {
				if (!first) out += ',';
				first = false;
				EscapeTo(out, kv.first);
				out += ':';
				kv.second.DumpTo(out);
			}
			out += '}';
			break;
		}
		}
	}

	// Recursive-descent parser over a character range [cur, end). Created by parse(); each method
	// advances cur past what it consumed and returns false on a syntax error (cur then points near it).
	struct Parser {
		const char* cur;   // next character to read
		const char* end;   // one past the last input character
		int unused;        // placeholder, always 0 (kept so the aggregate initializer in parse() matches)

		// Skips JSON whitespace (space, tab, LF, CR).
		void ws() {
			while (cur < end && (*cur == ' ' || *cur == '\t' || *cur == '\n' || *cur == '\r')) ++cur;
		}
		// Consumes the exact literal s ("null", "true", "false") if it is next; leaves cur unchanged
		// and returns false otherwise.
		bool lit(const char* s) {
			const char* p = cur;   // tentative position, committed to cur only on a full match
			while (*s) {
				if (p >= end || *p != *s) return false;
				++p; ++s;
			}
			cur = p;
			return true;
		}
		// Appends Unicode code point cp to out encoded as UTF-8 (1-4 bytes). cp must be <= 0x10FFFF.
		static void AppendUtf8(std::string& out, uint32_t cp) {
			if (cp < 0x80) out += static_cast<char>(cp);
			else if (cp < 0x800) {
				out += static_cast<char>(0xC0 | (cp >> 6));
				out += static_cast<char>(0x80 | (cp & 0x3F));
			} else if (cp < 0x10000) {
				out += static_cast<char>(0xE0 | (cp >> 12));
				out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
				out += static_cast<char>(0x80 | (cp & 0x3F));
			} else {
				out += static_cast<char>(0xF0 | (cp >> 18));
				out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
				out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
				out += static_cast<char>(0x80 | (cp & 0x3F));
			}
		}
		// Reads exactly 4 hex digits (the XXXX of \uXXXX) into v. Returns false if fewer than 4 characters
		// remain or a non-hex digit is found.
		bool hex4(uint32_t& v) {
			if (end - cur < 4) return false;
			v = 0;
			for (int i = 0; i < 4; ++i) {
				char c = *cur++;
				v <<= 4;
				if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
				else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
				else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
				else return false;
			}
			return true;
		}
		// Parses a quoted string starting at cur and appends its decoded content to out (escapes resolved,
		// \uXXXX converted to UTF-8). Rejects raw control characters, unknown escapes and missing quotes.
		bool str(std::string& out) {
			if (cur >= end || *cur != '"') return false;
			++cur;
			while (cur < end) {
				char c = *cur++;
				if (c == '"') return true;
				if (static_cast<unsigned char>(c) < 0x20) return false;
				if (c != '\\') { out += c; continue; }   // ordinary character (UTF-8 bytes pass through)
				if (cur >= end) return false;
				char e = *cur++;
				switch (e) {
				case '"': out += '"'; break;
				case '\\': out += '\\'; break;
				case '/': out += '/'; break;
				case 'b': out += '\b'; break;
				case 'f': out += '\f'; break;
				case 'n': out += '\n'; break;
				case 'r': out += '\r'; break;
				case 't': out += '\t'; break;
				case 'u': {
					uint32_t cp;   // decoded code point
					if (!hex4(cp)) return false;
					// A high surrogate must be followed by \u + low surrogate; the pair is combined into one
					// code point above U+FFFF. (A lone low surrogate is passed through unchecked.)
					if (cp >= 0xD800 && cp <= 0xDBFF) {
						uint32_t lo;   // the low (trailing) surrogate
						if (end - cur < 6 || cur[0] != '\\' || cur[1] != 'u') return false;
						cur += 2;
						if (!hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) return false;
						cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
					}
					AppendUtf8(out, cp);
					break;
				}
				default: return false;
				}
			}
			return false;
		}
		// Parses any JSON value at cur into out, dispatching on its first character.
		//   depth : current nesting level; values nested deeper than 64 are rejected to prevent stack
		//           overflow on hostile input.
		// Leading whitespace must already be skipped by the caller.
		bool value(Value& out, int depth) {
			if (depth > 64 || cur >= end) return false;
			char c = *cur;   // first character decides the value type
			if (c == 'n') { if (!lit("null")) return false; out = Value(); return true; }
			if (c == 't') { if (!lit("true")) return false; out = Value(true); return true; }
			if (c == 'f') { if (!lit("false")) return false; out = Value(false); return true; }
			if (c == '"') {
				std::string s;
				if (!str(s)) return false;
				out = Value(std::move(s));
				return true;
			}
			// Array: '[' [value {',' value}] ']'
			if (c == '[') {
				++cur;
				Array arr;
				ws();
				if (cur < end && *cur == ']') { ++cur; out = Value(std::move(arr)); return true; }
				for (;;) {
					Value v;
					ws();
					if (!value(v, depth + 1)) return false;
					arr.push_back(std::move(v));
					ws();
					if (cur >= end) return false;
					if (*cur == ',') { ++cur; continue; }
					if (*cur == ']') { ++cur; break; }
					return false;
				}
				out = Value(std::move(arr));
				return true;
			}
			// Object: '{' [string ':' value {',' string ':' value}] '}'. Duplicate keys: the last one wins.
			if (c == '{') {
				++cur;
				Object obj;
				ws();
				if (cur < end && *cur == '}') { ++cur; out = Value(std::move(obj)); return true; }
				for (;;) {
					ws();
					std::string key;
					if (!str(key)) return false;
					ws();
					if (cur >= end || *cur != ':') return false;
					++cur;
					ws();
					Value v;
					if (!value(v, depth + 1)) return false;
					obj[key] = std::move(v);
					ws();
					if (cur >= end) return false;
					if (*cur == ',') { ++cur; continue; }
					if (*cur == '}') { ++cur; break; }
					return false;
				}
				out = Value(std::move(obj));
				return true;
			}
			// Number: collect all characters that may appear in a number, then let strtod validate the
			// whole token. Slightly more lenient than strict JSON (e.g. leading zeros are accepted).
			if (c == '-' || (c >= '0' && c <= '9')) {
				const char* start = cur;   // first character of the number token
				if (*cur == '-') ++cur;
				while (cur < end && ((*cur >= '0' && *cur <= '9') || *cur == '.' || *cur == 'e' ||
									 *cur == 'E' || *cur == '+' || *cur == '-')) ++cur;
				std::string num(start, cur);
				char* stop = nullptr;   // where strtod stopped; must be the end of the token
				double d = std::strtod(num.c_str(), &stop);
				if (!stop || *stop != '\0') return false;
				out = Value(d);
				return true;
			}
			return false;
		}
	};

	// Storage. Only the member matching t_ is meaningful; the others stay at their defaults (a simple
	// tagged layout rather than a union/variant, trading memory for simplicity).
	Type t_ = Type::Null;   // current type
	bool b_ = false;        // Bool value
	double n_ = 0.0;        // Number value
	std::string s_;         // String value (UTF-8)
	Array a_;               // Array elements
	Object o_;              // Object members
};

} // namespace mj
