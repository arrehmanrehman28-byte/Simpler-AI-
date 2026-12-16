#include "simpler/json.hpp"

#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace simpler {
namespace {

const Json kNullJson{};
constexpr int kMaxDepth = 128;

void escape_string(const std::string& s, std::string& out) {
  out.push_back('"');
  for (unsigned char c : s) {
    switch (c) {
      case '"':  out += "\\\""; break;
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
          out.push_back(static_cast<char>(c));
        }
    }
  }
  out.push_back('"');
}

void append_utf8(uint32_t cp, std::string& out) {
  if (cp <= 0x7F) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FF) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0x10FFFF) {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

class Parser {
public:
  explicit Parser(const std::string& s) : s_(s) {}

  bool parse_root(Json& out, std::string& err) {
    skip_ws();
    if (!parse_value(out, 0, err)) return false;
    skip_ws();
    if (pos_ != s_.size()) {
      err = "unexpected trailing character at offset " + std::to_string(pos_);
      return false;
    }
    return true;
  }

private:
  const std::string& s_;
  size_t pos_ = 0;

  void skip_ws() {
    while (pos_ < s_.size()) {
      char c = s_[pos_];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        ++pos_;
      } else {
        break;
      }
    }
  }

  bool parse_value(Json& out, int depth, std::string& err) {
    if (depth > kMaxDepth) {
      err = "JSON nesting depth exceeded";
      return false;
    }
    skip_ws();
    if (pos_ >= s_.size()) {
      err = "unexpected end of JSON input";
      return false;
    }
    char c = s_[pos_];
    if (c == 'n') return parse_literal("null", Json(nullptr), out, err);
    if (c == 't') return parse_literal("true", Json(true), out, err);
    if (c == 'f') return parse_literal("false", Json(false), out, err);
    if (c == '"') {
      std::string str;
      if (!parse_string(str, err)) return false;
      out = Json(std::move(str));
      return true;
    }
    if (c == '[') return parse_array(out, depth, err);
    if (c == '{') return parse_object(out, depth, err);
    if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
      return parse_number(out, err);
    }
    err = std::string("unexpected token '") + c + "' at offset " + std::to_string(pos_);
    return false;
  }

  bool parse_literal(const char* lit, Json val, Json& out, std::string& err) {
    size_t n = std::strlen(lit);
    if (s_.compare(pos_, n, lit) != 0) {
      err = "invalid literal at offset " + std::to_string(pos_);
      return false;
    }
    pos_ += n;
    out = std::move(val);
    return true;
  }

  bool parse_hex4(uint32_t& out) {
    if (pos_ + 4 > s_.size()) return false;
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
      char c = s_[pos_++];
      v <<= 4;
      if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
      else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(10 + c - 'a');
      else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(10 + c - 'A');
      else return false;
    }
    out = v;
    return true;
  }

  bool parse_string(std::string& out, std::string& err) {
    if (pos_ >= s_.size() || s_[pos_] != '"') {
      err = "expected '\"' at offset " + std::to_string(pos_);
      return false;
    }
    ++pos_;
    out.clear();
    while (pos_ < s_.size()) {
      unsigned char c = static_cast<unsigned char>(s_[pos_++]);
      if (c == '"') return true;
      if (c < 0x20) {
        err = "unescaped control character in string at offset " + std::to_string(pos_);
        return false;
      }
      if (c == '\\') {
        if (pos_ >= s_.size()) {
          err = "unterminated escape sequence";
          return false;
        }
        char e = s_[pos_++];
        switch (e) {
          case '"':  out.push_back('"'); break;
          case '\\': out.push_back('\\'); break;
          case '/':  out.push_back('/'); break;
          case 'b':  out.push_back('\b'); break;
          case 'f':  out.push_back('\f'); break;
          case 'n':  out.push_back('\n'); break;
          case 'r':  out.push_back('\r'); break;
          case 't':  out.push_back('\t'); break;
          case 'u': {
            uint32_t cp = 0;
            if (!parse_hex4(cp)) {
              err = "invalid \\u escape at offset " + std::to_string(pos_);
              return false;
            }
            if (cp >= 0xD800 && cp <= 0xDBFF) {
              if (pos_ + 2 <= s_.size() && s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                pos_ += 2;
                uint32_t lo = 0;
                if (!parse_hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) {
                  err = "invalid UTF-16 surrogate pair";
                  return false;
                }
                cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
              }
            }
            append_utf8(cp, out);
            break;
          }
          default:
            err = std::string("invalid escape '\\") + e + "'";
            return false;
        }
      } else {
        out.push_back(static_cast<char>(c));
      }
    }
    err = "unterminated JSON string";
    return false;
  }

  bool parse_number(Json& out, std::string& err) {
    size_t start = pos_;
    if (s_[pos_] == '-') ++pos_;
    if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
      err = "invalid number at offset " + std::to_string(start);
      return false;
    }
    if (s_[pos_] == '0') {
      ++pos_;
      if (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
        err = "leading zero in number at offset " + std::to_string(start);
        return false;
      }
    } else {
      while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }
    bool is_float = false;
    if (pos_ < s_.size() && s_[pos_] == '.') {
      is_float = true;
      ++pos_;
      if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
        err = "invalid fractional number at offset " + std::to_string(start);
        return false;
      }
      while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }
    if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
      is_float = true;
      ++pos_;
      if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
      if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
        err = "invalid exponent in number at offset " + std::to_string(start);
        return false;
      }
      while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }
    std::string tok = s_.substr(start, pos_ - start);
    errno = 0;
    if (!is_float) {
      char* end = nullptr;
      long long v = std::strtoll(tok.c_str(), &end, 10);
      if (errno == 0 && end && *end == '\0') {
        out = Json(static_cast<int64_t>(v));
        return true;
      }
    }
    errno = 0;
    char* end = nullptr;
    double d = std::strtod(tok.c_str(), &end);
    if (errno == ERANGE || !end || *end != '\0' || !std::isfinite(d)) {
      err = "number out of range at offset " + std::to_string(start);
      return false;
    }
    out = Json(d);
    return true;
  }

  bool parse_array(Json& out, int depth, std::string& err) {
    ++pos_; // '['
    Json arr = Json::array();
    skip_ws();
    if (pos_ < s_.size() && s_[pos_] == ']') {
      ++pos_;
      out = std::move(arr);
      return true;
    }
    while (true) {
      Json elem;
      if (!parse_value(elem, depth + 1, err)) return false;
      arr.push_back(std::move(elem));
      skip_ws();
      if (pos_ >= s_.size()) {
        err = "unterminated JSON array";
        return false;
      }
      if (s_[pos_] == ']') {
        ++pos_;
        out = std::move(arr);
        return true;
      }
      if (s_[pos_] != ',') {
        err = "expected ',' or ']' at offset " + std::to_string(pos_);
        return false;
      }
      ++pos_;
    }
  }

  bool parse_object(Json& out, int depth, std::string& err) {
    ++pos_; // '{'
    Json obj = Json::object();
    skip_ws();
    if (pos_ < s_.size() && s_[pos_] == '}') {
      ++pos_;
      out = std::move(obj);
      return true;
    }
    while (true) {
      skip_ws();
      std::string key;
      if (!parse_string(key, err)) return false;
      skip_ws();
      if (pos_ >= s_.size() || s_[pos_] != ':') {
        err = "expected ':' after object key at offset " + std::to_string(pos_);
        return false;
      }
      ++pos_;
      Json val;
      if (!parse_value(val, depth + 1, err)) return false;
      obj[key] = std::move(val);
      skip_ws();
      if (pos_ >= s_.size()) {
        err = "unterminated JSON object";
        return false;
      }
      if (s_[pos_] == '}') {
        ++pos_;
        out = std::move(obj);
        return true;
      }
      if (s_[pos_] != ',') {
        err = "expected ',' or '}' at offset " + std::to_string(pos_);
        return false;
      }
      ++pos_;
    }
  }
};

} // namespace

bool Json::as_bool(bool def) const {
  return type_ == Type::Bool ? b_ : def;
}

int64_t Json::as_int(int64_t def) const {
  if (type_ == Type::Int) return i_;
  if (type_ == Type::Double) return static_cast<int64_t>(d_);
  return def;
}

uint64_t Json::as_uint(uint64_t def) const {
  if (type_ == Type::Int && i_ >= 0) return static_cast<uint64_t>(i_);
  if (type_ == Type::Double && d_ >= 0.0) return static_cast<uint64_t>(d_);
  return def;
}

double Json::as_double(double def) const {
  if (type_ == Type::Double) return d_;
  if (type_ == Type::Int) return static_cast<double>(i_);
  return def;
}

std::string Json::as_string(const std::string& def) const {
  return type_ == Type::String ? s_ : def;
}

bool Json::contains(const std::string& key) const {
  if (type_ != Type::Object) return false;
  for (const auto& kv : o_) {
    if (kv.first == key) return true;
  }
  return false;
}

void Json::erase(const std::string& key) {
  if (type_ != Type::Object) return;
  for (auto it = o_.begin(); it != o_.end(); ++it) {
    if (it->first == key) {
      o_.erase(it);
      return;
    }
  }
}

const Json& Json::operator[](const std::string& key) const {
  if (type_ != Type::Object) return kNullJson;
  for (const auto& kv : o_) {
    if (kv.first == key) return kv.second;
  }
  return kNullJson;
}

Json& Json::operator[](const std::string& key) {
  if (type_ == Type::Null) type_ = Type::Object;
  for (auto& kv : o_) {
    if (kv.first == key) return kv.second;
  }
  o_.emplace_back(key, Json());
  return o_.back().second;
}

const Json& Json::operator[](size_t idx) const {
  return at(idx);
}

const Json& Json::at(size_t idx) const {
  if (type_ != Type::Array || idx >= a_.size()) return kNullJson;
  return a_[idx];
}

size_t Json::size() const {
  if (type_ == Type::Array) return a_.size();
  if (type_ == Type::Object) return o_.size();
  if (type_ == Type::String) return s_.size();
  return 0;
}

void Json::push_back(Json v) {
  if (type_ == Type::Null) type_ = Type::Array;
  a_.push_back(std::move(v));
}

std::string Json::dump(int indent) const {
  std::string out;
  out.reserve(128);
  dump_impl(out, indent, 0);
  return out;
}

void Json::dump_impl(std::string& out, int indent, int depth) const {
  auto nl = [&](int d) {
    if (indent >= 0) {
      out.push_back('\n');
      out.append(static_cast<size_t>(d * indent), ' ');
    }
  };
  switch (type_) {
    case Type::Null:
      out += "null";
      break;
    case Type::Bool:
      out += b_ ? "true" : "false";
      break;
    case Type::Int:
      out += std::to_string(i_);
      break;
    case Type::Double: {
      if (!std::isfinite(d_)) {
        out += "null";
      } else {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.12g", d_);
        if (std::strchr(buf, '.') == nullptr && std::strchr(buf, 'e') == nullptr &&
            std::strchr(buf, 'E') == nullptr) {
          std::strncat(buf, ".0", sizeof(buf) - std::strlen(buf) - 1);
        }
        out += buf;
      }
      break;
    }
    case Type::String:
      escape_string(s_, out);
      break;
    case Type::Array:
      out.push_back('[');
      for (size_t i = 0; i < a_.size(); ++i) {
        if (i > 0) out.push_back(',');
        if (indent >= 0) nl(depth + 1);
        a_[i].dump_impl(out, indent, depth + 1);
      }
      if (!a_.empty() && indent >= 0) nl(depth);
      out.push_back(']');
      break;
    case Type::Object:
      out.push_back('{');
      for (size_t i = 0; i < o_.size(); ++i) {
        if (i > 0) out.push_back(',');
        if (indent >= 0) nl(depth + 1);
        escape_string(o_[i].first, out);
        out += (indent >= 0) ? ": " : ":";
        o_[i].second.dump_impl(out, indent, depth + 1);
      }
      if (!o_.empty() && indent >= 0) nl(depth);
      out.push_back('}');
      break;
  }
}

bool Json::parse(const std::string& input, Json& out, std::string& err) {
  Parser p(input);
  return p.parse_root(out, err);
}

} // namespace simpler
