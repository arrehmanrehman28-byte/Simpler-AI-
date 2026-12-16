#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace simpler {

// Compact RFC 8259 JSON value preserving object key insertion order.
class Json {
public:
  enum class Type { Null, Bool, Int, Double, String, Array, Object };

  using Array = std::vector<Json>;
  using Object = std::vector<std::pair<std::string, Json>>;

  Json() : type_(Type::Null) {}
  Json(std::nullptr_t) : type_(Type::Null) {}
  Json(bool b) : type_(Type::Bool), b_(b) {}
  Json(int v) : type_(Type::Int), i_(v) {}
  Json(uint32_t v) : type_(Type::Int), i_(v) {}
  Json(int64_t v) : type_(Type::Int), i_(v) {}
  Json(uint64_t v) : type_(Type::Int), i_(static_cast<int64_t>(v)) {}
  Json(double v) : type_(Type::Double), d_(v) {}
  Json(const char* s) : type_(Type::String), s_(s ? s : "") {}
  Json(std::string s) : type_(Type::String), s_(std::move(s)) {}
  Json(Array a) : type_(Type::Array), a_(std::move(a)) {}
  Json(Object o) : type_(Type::Object), o_(std::move(o)) {}

  static Json object() { return Json(Object{}); }
  static Json array() { return Json(Array{}); }

  Type type() const { return type_; }
  bool is_null() const { return type_ == Type::Null; }
  bool is_bool() const { return type_ == Type::Bool; }
  bool is_int() const { return type_ == Type::Int; }
  bool is_double() const { return type_ == Type::Double; }
  bool is_number() const { return type_ == Type::Int || type_ == Type::Double; }
  bool is_string() const { return type_ == Type::String; }
  bool is_array() const { return type_ == Type::Array; }
  bool is_object() const { return type_ == Type::Object; }

  bool as_bool(bool def = false) const;
  int64_t as_int(int64_t def = 0) const;
  uint64_t as_uint(uint64_t def = 0) const;
  double as_double(double def = 0.0) const;
  std::string as_string(const std::string& def = "") const;

  const Array& as_array() const { return a_; }
  Array& as_array() { return a_; }
  const Object& as_object() const { return o_; }
  Object& as_object() { return o_; }

  bool contains(const std::string& key) const;
  void erase(const std::string& key);
  const Json& operator[](const std::string& key) const;
  Json& operator[](const std::string& key);
  const Json& operator[](size_t idx) const;
  const Json& at(size_t idx) const;
  size_t size() const;
  bool empty() const { return size() == 0; }
  void push_back(Json v);

  // Serialize to JSON. indent < 0 produces compact single-line output.
  std::string dump(int indent = -1) const;

  // Parse a JSON document. Returns true on success; populates err on failure.
  static bool parse(const std::string& input, Json& out, std::string& err);

private:
  Type type_ = Type::Null;
  bool b_ = false;
  int64_t i_ = 0;
  double d_ = 0.0;
  std::string s_;
  Array a_;
  Object o_;

  void dump_impl(std::string& out, int indent, int depth) const;
};

} // namespace simpler
