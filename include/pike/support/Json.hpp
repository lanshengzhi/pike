#pragma once

#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::json {

struct Null {
  bool operator==(const Null&) const = default;
};

struct RawJson {
  std::string str{};
  bool operator==(const RawJson&) const = default;
};

class Value;
using Array = std::vector<Value>;
using Object = std::map<std::string, Value, std::less<>>;

// Owned JSON DOM value preserving 64-bit signed/unsigned integer precision,
// floating-point values, verbatim RawJson fragments, arrays, and sorted
// string-keyed objects.
class Value {
 public:
  using Storage = std::variant<Null, bool, std::int64_t, std::uint64_t, double,
                               std::string, RawJson, Array, Object>;

  Value() noexcept = default;
  // NOLINTBEGIN(cppcoreguidelines-explicit-constructor) -- JSON DOM value
  // literal conversions
  Value(std::nullptr_t) noexcept : data_(Null{}) {}
  Value(Null) noexcept : data_(Null{}) {}
  Value(bool v) noexcept : data_(v) {}

  template <std::signed_integral T>
    requires(!std::same_as<T, bool> && !std::same_as<T, char>)
  Value(T v) noexcept : data_(static_cast<std::int64_t>(v)) {}

  template <std::unsigned_integral T>
    requires(!std::same_as<T, bool> && !std::same_as<T, char>)
  Value(T v) noexcept : data_(static_cast<std::uint64_t>(v)) {}

  Value(double v) noexcept : data_(v) {}
  Value(const char* s) : data_(s != nullptr ? std::string{s} : std::string{}) {}
  Value(std::string_view s) : data_(std::string{s}) {}
  Value(std::string s) noexcept : data_(std::move(s)) {}
  Value(RawJson raw) noexcept : data_(std::move(raw)) {}
  Value(Array arr) noexcept : data_(std::move(arr)) {}
  Value(Object obj) noexcept : data_(std::move(obj)) {}
  // NOLINTEND(cppcoreguidelines-explicit-constructor)

  [[nodiscard]] static Value MakeObject(
      std::initializer_list<std::pair<std::string_view, Value>> fields);
  [[nodiscard]] static Value MakeArray(std::initializer_list<Value> items);

  [[nodiscard]] const Storage& Raw() const noexcept PIKE_LIFETIMEBOUND {
    return data_;
  }
  [[nodiscard]] Storage& Raw() noexcept PIKE_LIFETIMEBOUND { return data_; }

  [[nodiscard]] bool IsNull() const noexcept {
    return std::holds_alternative<Null>(data_);
  }
  [[nodiscard]] bool IsBool() const noexcept {
    return std::holds_alternative<bool>(data_);
  }
  [[nodiscard]] bool IsInt() const noexcept {
    return std::holds_alternative<std::int64_t>(data_);
  }
  [[nodiscard]] bool IsUint() const noexcept {
    return std::holds_alternative<std::uint64_t>(data_);
  }
  [[nodiscard]] bool IsNumber() const noexcept {
    return IsInt() || IsUint() || std::holds_alternative<double>(data_);
  }
  [[nodiscard]] bool IsString() const noexcept {
    return std::holds_alternative<std::string>(data_);
  }
  [[nodiscard]] bool IsRaw() const noexcept {
    return std::holds_alternative<RawJson>(data_);
  }
  [[nodiscard]] bool IsArray() const noexcept {
    return std::holds_alternative<Array>(data_);
  }
  [[nodiscard]] bool IsObject() const noexcept {
    return std::holds_alternative<Object>(data_);
  }

  [[nodiscard]] std::optional<bool> AsBool() const noexcept;
  [[nodiscard]] std::optional<std::int64_t> AsInt64() const noexcept;
  [[nodiscard]] std::optional<std::uint64_t> AsUint64() const noexcept;
  [[nodiscard]] std::optional<double> AsDouble() const noexcept;
  [[nodiscard]] const std::string* AsString() const noexcept PIKE_LIFETIMEBOUND;
  [[nodiscard]] const RawJson* AsRaw() const noexcept PIKE_LIFETIMEBOUND;
  [[nodiscard]] const Array* AsArray() const noexcept PIKE_LIFETIMEBOUND;
  [[nodiscard]] Array* AsArray() noexcept PIKE_LIFETIMEBOUND;
  [[nodiscard]] const Object* AsObject() const noexcept PIKE_LIFETIMEBOUND;
  [[nodiscard]] Object* AsObject() noexcept PIKE_LIFETIMEBOUND;

  [[nodiscard]] const Value* Find(std::string_view key) const noexcept
      PIKE_LIFETIMEBOUND;
  [[nodiscard]] bool Contains(std::string_view key) const noexcept {
    return Find(key) != nullptr;
  }
  [[nodiscard]] std::optional<std::string_view> GetString(
      std::string_view key) const noexcept PIKE_LIFETIMEBOUND;
  [[nodiscard]] std::optional<bool> GetBool(
      std::string_view key) const noexcept;
  [[nodiscard]] std::optional<std::int64_t> GetInt64(
      std::string_view key) const noexcept;
  [[nodiscard]] std::optional<std::uint64_t> GetUint64(
      std::string_view key) const noexcept;
  [[nodiscard]] std::optional<double> GetDouble(
      std::string_view key) const noexcept;
  [[nodiscard]] const Array* GetArray(std::string_view key) const noexcept
      PIKE_LIFETIMEBOUND;
  [[nodiscard]] const Object* GetObject(std::string_view key) const noexcept
      PIKE_LIFETIMEBOUND;

  bool operator==(const Value&) const = default;

 private:
  Storage data_{Null{}};
};

class View;

// Zero-allocation forward cursor over a JSON array inside a parsed Doc.
class ArrayCursor {
 public:
  ArrayCursor() noexcept = default;
  [[nodiscard]] bool Next() noexcept;
  [[nodiscard]] View Value() const noexcept;

 private:
  friend class View;
  std::size_t index_{0};
  std::size_t count_{0};
  void* next_ptr_{nullptr};
  void* current_ptr_{nullptr};
};

// Zero-allocation forward cursor over a JSON object inside a parsed Doc.
class ObjectCursor {
 public:
  ObjectCursor() noexcept = default;
  [[nodiscard]] bool Next() noexcept;
  [[nodiscard]] std::string_view Key() const noexcept;
  [[nodiscard]] View Value() const noexcept;

 private:
  friend class View;
  std::size_t index_{0};
  std::size_t count_{0};
  void* next_ptr_{nullptr};
  void* key_ptr_{nullptr};
  void* val_ptr_{nullptr};
};

// Non-owning zero-copy view into a parsed JSON document (`Doc`).
// Valid as long as the owning `Doc` stays alive.
class View {
 public:
  View() noexcept = default;
  explicit View(void* raw) noexcept : raw_(raw) {}

  [[nodiscard]] explicit operator bool() const noexcept {
    return raw_ != nullptr;
  }

  [[nodiscard]] bool IsNull() const noexcept;
  [[nodiscard]] bool IsBool() const noexcept;
  [[nodiscard]] bool IsInt() const noexcept;
  [[nodiscard]] bool IsUint() const noexcept;
  [[nodiscard]] bool IsNumber() const noexcept;
  [[nodiscard]] bool IsString() const noexcept;
  [[nodiscard]] bool IsArray() const noexcept;
  [[nodiscard]] bool IsObject() const noexcept;

  [[nodiscard]] std::optional<bool> AsBool() const noexcept;
  [[nodiscard]] std::optional<std::int64_t> AsInt64() const noexcept;
  [[nodiscard]] std::optional<std::uint64_t> AsUint64() const noexcept;
  [[nodiscard]] std::optional<double> AsDouble() const noexcept;
  [[nodiscard]] std::optional<std::string_view> AsString() const noexcept;
  [[nodiscard]] std::string AsRawJson() const;

  [[nodiscard]] std::size_t Size() const noexcept;
  [[nodiscard]] View At(std::size_t index) const noexcept;
  [[nodiscard]] View Find(std::string_view key) const noexcept;
  [[nodiscard]] bool Contains(std::string_view key) const noexcept {
    return static_cast<bool>(Find(key));
  }

  [[nodiscard]] std::optional<std::string_view> GetString(
      std::string_view key) const noexcept;
  [[nodiscard]] std::optional<bool> GetBool(
      std::string_view key) const noexcept;
  [[nodiscard]] std::optional<std::int64_t> GetInt64(
      std::string_view key) const noexcept;
  [[nodiscard]] std::optional<std::uint64_t> GetUint64(
      std::string_view key) const noexcept;
  [[nodiscard]] std::optional<double> GetDouble(
      std::string_view key) const noexcept;

  [[nodiscard]] ArrayCursor ArrayIter() const noexcept;
  [[nodiscard]] ObjectCursor ObjectIter() const noexcept;

  [[nodiscard]] Status RejectDuplicateKeys() const;
  // Rejects keys outside `allowed` with ErrorCode::kInvalidArgument.
  [[nodiscard]] Status RejectUnknownKeys(
      std::span<const std::string_view> allowed) const;

  // Materializes this view and its descendants into an owned `Value`.
  [[nodiscard]] Value ToValue() const;

 private:
  friend class ArrayCursor;
  friend class ObjectCursor;
  void* raw_{nullptr};
};

// Move-only RAII owner of a parsed JSON arena document.
class Doc {
 public:
  Doc() noexcept = default;
  ~Doc() noexcept;
  Doc(Doc&& other) noexcept;
  Doc& operator=(Doc&& other) noexcept;
  Doc(const Doc&) = delete;
  Doc& operator=(const Doc&) = delete;

  [[nodiscard]] explicit operator bool() const noexcept {
    return doc_ != nullptr;
  }
  [[nodiscard]] View Root() const noexcept PIKE_LIFETIMEBOUND;

 private:
  friend Result<Doc> ParseDoc(std::string_view raw);
  explicit Doc(void* raw_doc) noexcept : doc_(raw_doc) {}
  void Reset() noexcept;
  void* doc_{nullptr};
};

// Streaming RFC-8259 JSON builder backed by yyjson's mutable arena.
// Always escapes ASCII control characters (0x00-0x1F) per RFC-8259.
class Writer {
 public:
  Writer();
  ~Writer() noexcept;
  Writer(Writer&& other) noexcept;
  Writer& operator=(Writer&& other) noexcept;
  Writer(const Writer&) = delete;
  Writer& operator=(const Writer&) = delete;

  // Root or array element builders.
  void BeginObject();
  void EndObject();
  void BeginArray();
  void EndArray();

  // Named container fields inside the current object.
  void Key(std::string_view key);
  void BeginObject(std::string_view key);
  void BeginArray(std::string_view key);

  // Array element writers.
  void NullElem();
  void Elem(std::nullptr_t) { NullElem(); }
  void Elem(bool v);
  void Elem(std::int64_t v);
  void Elem(std::uint64_t v);
  template <std::signed_integral T>
    requires(!std::same_as<T, bool> && !std::same_as<T, char> &&
             !std::same_as<T, std::int64_t>)
  void Elem(T v) {
    Elem(static_cast<std::int64_t>(v));
  }
  template <std::unsigned_integral T>
    requires(!std::same_as<T, bool> && !std::same_as<T, char> &&
             !std::same_as<T, std::uint64_t>)
  void Elem(T v) {
    Elem(static_cast<std::uint64_t>(v));
  }
  void Elem(double v);
  void Elem(std::string_view v);
  void Elem(const std::string& v) { Elem(std::string_view{v}); }
  void Elem(const char* v) {
    Elem(v != nullptr ? std::string_view{v} : std::string_view{});
  }
  void Elem(const RawJson& raw);
  void Elem(const Value& v);

  // Named object field writers.
  void NullField(std::string_view key);
  void Field(std::string_view key, std::nullptr_t) { NullField(key); }
  void Field(std::string_view key, bool v);
  void Field(std::string_view key, std::int64_t v);
  void Field(std::string_view key, std::uint64_t v);
  template <std::signed_integral T>
    requires(!std::same_as<T, bool> && !std::same_as<T, char> &&
             !std::same_as<T, std::int64_t>)
  void Field(std::string_view key, T v) {
    Field(key, static_cast<std::int64_t>(v));
  }
  template <std::unsigned_integral T>
    requires(!std::same_as<T, bool> && !std::same_as<T, char> &&
             !std::same_as<T, std::uint64_t>)
  void Field(std::string_view key, T v) {
    Field(key, static_cast<std::uint64_t>(v));
  }
  void Field(std::string_view key, double v);
  void Field(std::string_view key, std::string_view v);
  void Field(std::string_view key, const std::string& v) {
    Field(key, std::string_view{v});
  }
  void Field(std::string_view key, const char* v) {
    Field(key, v != nullptr ? std::string_view{v} : std::string_view{});
  }
  void Field(std::string_view key, const RawJson& raw);
  void Field(std::string_view key, const Value& v);

  void RawField(std::string_view key, std::string_view raw_json);
  void StrArrayField(std::string_view key,
                     const std::vector<std::string>& items);
  void StrMapField(std::string_view key,
                   const std::map<std::string, std::string>& entries);

  template <typename T>
  void OptField(std::string_view key, const std::optional<T>& opt) {
    if (opt.has_value()) {
      Field(key, *opt);
    }
  }

  template <typename T>
  void NullableField(std::string_view key, const std::optional<T>& opt) {
    if (opt.has_value()) {
      Field(key, *opt);
    } else {
      NullField(key);
    }
  }

  [[nodiscard]] std::string Finish() const;
  [[nodiscard]] std::string FinishPretty() const;

 private:
  struct State;
  std::unique_ptr<State> state_;
};

// Parses strict RFC-8259 JSON into a zero-copy arena document.
[[nodiscard]] Result<Doc> ParseDoc(std::string_view raw);

// Parses strict RFC-8259 JSON into an owned `Value` tree.
[[nodiscard]] Result<Value> Parse(std::string_view raw);

// Serializes `Value` to compact RFC-8259 JSON (control bytes 0x00-0x1F
// escaped).
[[nodiscard]] std::string Write(const Value& value);

// Serializes `Value` to 2-space pretty RFC-8259 JSON.
[[nodiscard]] std::string WritePretty(const Value& value);

// Serializes a single string as a quoted, RFC-8259 escaped JSON string literal.
[[nodiscard]] std::string QuoteString(std::string_view text);

}  // namespace pike::json
