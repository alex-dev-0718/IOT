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

namespace mj {

class Value {
public:
	enum class Type { Null, Bool, Number, String, Array, Object };
	using Array = std::vector<Value>;
	using Object = std::map<std::string, Value>;

	Value() = default;
	Value(std::nullptr_t) {}
	Value(bool b) : t_(Type::Bool), b_(b) {}
	Value(int v) : t_(Type::Number), n_(v) {}
	Value(unsigned v) : t_(Type::Number), n_(v) {}
	Value(long v) : t_(Type::Number), n_(static_cast<double>(v)) {}
	Value(long long v) : t_(Type::Number), n_(static_cast<double>(v)) {}
	Value(unsigned long long v) : t_(Type::Number), n_(static_cast<double>(v)) {}
	Value(double v) : t_(Type::Number), n_(v) {}
	Value(const char* s) : t_(Type::String), s_(s ? s : "") {}
	Value(std::string s) : t_(Type::String), s_(std::move(s)) {}
	Value(Array a) : t_(Type::Array), a_(std::move(a)) {}
	Value(Object o) : t_(Type::Object), o_(std::move(o)) {}

	static Value MakeArray() { return Value(Array{}); }
	static Value MakeObject() { return Value(Object{}); }

	Type type() const { return t_; }
	bool isNull() const { return t_ == Type::Null; }
	bool isBool() const { return t_ == Type::Bool; }
	bool isNumber() const { return t_ == Type::Number; }
	bool isString() const { return t_ == Type::String; }
	bool isArray() const { return t_ == Type::Array; }
	bool isObject() const { return t_ == Type::Object; }

	std::string asString(const std::string& def = std::string()) const {
		switch (t_) {
		case Type::String: return s_;
		case Type::Number: return NumberToString(n_);
		case Type::Bool: return b_ ? "true" : "false";
		default: return def;
		}
	}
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
	long long asInt(long long def = 0) const {
		if (t_ == Type::Number || t_ == Type::String || t_ == Type::Bool) {
			double d = asDouble(static_cast<double>(def));
			return static_cast<long long>(d);
		}
		return def;
	}
	bool asBool(bool def = false) const {
		if (t_ == Type::Bool) return b_;
		if (t_ == Type::Number) return n_ != 0.0;
		if (t_ == Type::String) return s_ == "1" || s_ == "true" || s_ == "yes";
		return def;
	}

	const Value& operator[](const std::string& key) const {
		if (t_ == Type::Object) {
			auto it = o_.find(key);
			if (it != o_.end()) return it->second;
		}
		return Null();
	}
	Value& operator[](const std::string& key) {
		if (t_ != Type::Object) { *this = MakeObject(); }
		return o_[key];
	}
	const Value& at(size_t i) const {
		if (t_ == Type::Array && i < a_.size()) return a_[i];
		return Null();
	}
	bool has(const std::string& key) const {
		return t_ == Type::Object && o_.find(key) != o_.end();
	}
	size_t size() const {
		if (t_ == Type::Array) return a_.size();
		if (t_ == Type::Object) return o_.size();
		return 0;
	}
	void push(Value v) {
		if (t_ != Type::Array) { *this = MakeArray(); }
		a_.push_back(std::move(v));
	}
	const Array& items() const { static const Array empty; return t_ == Type::Array ? a_ : empty; }
	const Object& members() const { static const Object empty; return t_ == Type::Object ? o_ : empty; }

	std::string dump() const {
		std::string out;
		DumpTo(out);
		return out;
	}

	static bool parse(const std::string& text, Value& out, std::string* err = nullptr) {
		Parser p{ text.data(), text.data() + text.size(), 0 };
		p.ws();
		if (!p.value(out, 0)) {
			if (err) *err = "invalid JSON near offset " + std::to_string(p.cur - text.data());
			return false;
		}
		p.ws();
		if (p.cur != p.end) {
			if (err) *err = "trailing characters after JSON";
			return false;
		}
		return true;
	}

private:
	static const Value& Null() { static const Value n; return n; }

	static std::string NumberToString(double v) {
		if (!std::isfinite(v)) return "null";
		char buf[64];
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
					char buf[8];
					std::snprintf(buf, sizeof(buf), "\\u%04x", c);
					out += buf;
				} else {
					out += static_cast<char>(c);
				}
			}
		}
		out += '"';
	}

	void DumpTo(std::string& out) const {
		switch (t_) {
		case Type::Null: out += "null"; break;
		case Type::Bool: out += b_ ? "true" : "false"; break;
		case Type::Number: out += NumberToString(n_); break;
		case Type::String: EscapeTo(out, s_); break;
		case Type::Array: {
			out += '[';
			bool first = true;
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
			bool first = true;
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

	struct Parser {
		const char* cur;
		const char* end;
		int unused;

		void ws() {
			while (cur < end && (*cur == ' ' || *cur == '\t' || *cur == '\n' || *cur == '\r')) ++cur;
		}
		bool lit(const char* s) {
			const char* p = cur;
			while (*s) {
				if (p >= end || *p != *s) return false;
				++p; ++s;
			}
			cur = p;
			return true;
		}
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
		bool str(std::string& out) {
			if (cur >= end || *cur != '"') return false;
			++cur;
			while (cur < end) {
				char c = *cur++;
				if (c == '"') return true;
				if (static_cast<unsigned char>(c) < 0x20) return false;
				if (c != '\\') { out += c; continue; }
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
					uint32_t cp;
					if (!hex4(cp)) return false;
					if (cp >= 0xD800 && cp <= 0xDBFF) {
						uint32_t lo;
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
		bool value(Value& out, int depth) {
			if (depth > 64 || cur >= end) return false;
			char c = *cur;
			if (c == 'n') { if (!lit("null")) return false; out = Value(); return true; }
			if (c == 't') { if (!lit("true")) return false; out = Value(true); return true; }
			if (c == 'f') { if (!lit("false")) return false; out = Value(false); return true; }
			if (c == '"') {
				std::string s;
				if (!str(s)) return false;
				out = Value(std::move(s));
				return true;
			}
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
			if (c == '-' || (c >= '0' && c <= '9')) {
				const char* start = cur;
				if (*cur == '-') ++cur;
				while (cur < end && ((*cur >= '0' && *cur <= '9') || *cur == '.' || *cur == 'e' ||
									 *cur == 'E' || *cur == '+' || *cur == '-')) ++cur;
				std::string num(start, cur);
				char* stop = nullptr;
				double d = std::strtod(num.c_str(), &stop);
				if (!stop || *stop != '\0') return false;
				out = Value(d);
				return true;
			}
			return false;
		}
	};

	Type t_ = Type::Null;
	bool b_ = false;
	double n_ = 0.0;
	std::string s_;
	Array a_;
	Object o_;
};

} // namespace mj
