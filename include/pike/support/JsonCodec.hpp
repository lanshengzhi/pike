#pragma once

#include "pike/support/Json.hpp"
#include "pike/support/Result.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::json {

enum class UnknownKeyPolicy : std::uint8_t {
  kReject = 0,
  kWarn,
  kIgnore,
};

enum class InvalidFieldPolicy : std::uint8_t {
  kFail = 0,
  kWarnAndKeepDefault,
};

enum class DecodeWarningKind : std::uint8_t {
  kUnknownKey = 0,
  kInvalidField,
};

struct DecodeWarning {
  DecodeWarningKind kind{DecodeWarningKind::kUnknownKey};
  std::string path{};
  std::string key{};
  std::string message{};

  bool operator==(const DecodeWarning&) const = default;
};

struct DecodePolicy {
  UnknownKeyPolicy unknown_keys{UnknownKeyPolicy::kReject};
  InvalidFieldPolicy invalid_fields{InvalidFieldPolicy::kFail};
  bool merge_maps{false};
  std::span<const std::string_view> ignored_root_keys{};
  bool (*include_root_field)(std::string_view){nullptr};
  std::vector<DecodeWarning>* warnings{nullptr};
};

struct SchemaOptions {
  bool additional_properties{false};
  bool (*include_root_field)(std::string_view){nullptr};
};

struct FieldOptions {
  std::string_view description{};
  bool required{false};
  bool nullable{false};
  bool emit_null{false};
  bool omit_empty{false};
  bool non_empty{false};
  std::optional<std::int64_t> minimum{};
  std::optional<std::int64_t> maximum{};
  std::optional<double> min_number{};
  std::optional<double> max_number{};
  std::optional<std::size_t> min_items{};
  std::optional<std::size_t> max_items{};
  std::span<const std::string_view> allowed_values{};
};

template <typename StructT, typename MemberT>
struct FieldDescriptor {
  using StructType = StructT;
  using MemberType = MemberT;
  using DecodeFn = Status (*)(View, MemberT&);

  std::string_view key{};
  MemberT StructT::* member{};
  FieldOptions options{};
  DecodeFn custom_decode{nullptr};
};

template <typename StructT, typename MemberT>
[[nodiscard]] constexpr FieldDescriptor<StructT, MemberT> Field(
    std::string_view key, MemberT StructT::* member, FieldOptions options = {},
    Status (*custom_decode)(View, MemberT&) = nullptr) noexcept {
  return FieldDescriptor<StructT, MemberT>{
      .key = key,
      .member = member,
      .options = options,
      .custom_decode = custom_decode,
  };
}

template <typename StructT, typename MemberT>
[[nodiscard]] constexpr FieldDescriptor<StructT, MemberT> Field(
    std::string_view key, MemberT StructT::* member,
    Status (*custom_decode)(View, MemberT&)) noexcept {
  return FieldDescriptor<StructT, MemberT>{
      .key = key,
      .member = member,
      .options = {},
      .custom_decode = custom_decode,
  };
}

// Non-intrusive Wire Struct specialization point.
// Specialize `pike::json::JsonStruct<T>` with `static constexpr auto Fields()`
// returning a `std::tuple` of `pike::json::Field(...)` descriptors.
template <typename T>
struct JsonStruct;

// Custom scalar/enum codec specialization point.
// Specialize `pike::json::JsonValueCodec<T>` with:
//   static Status Decode(View val, T& out);
//   static void Encode(Writer& writer, const T& val);
// Optionally provide:
//   static void WriteSchema(Writer& writer, const FieldOptions& options);
template <typename T, typename Enable = void>
struct JsonValueCodec;

namespace detail {

template <typename T>
concept HasJsonStructFieldsFn = requires {
  { JsonStruct<T>::Fields() };
};

template <typename T>
concept HasIntrusiveJsonFieldsFn = requires {
  { T::JsonFields() };
};

template <typename T>
concept HasIntrusiveJsonFieldsVar = requires { T::kJsonFields; };

template <typename T>
struct IsTuple : std::false_type {};

template <typename... Ts>
struct IsTuple<std::tuple<Ts...>> : std::true_type {};

template <typename T>
constexpr auto GetFieldTable() noexcept {
  if constexpr (HasJsonStructFieldsFn<T>) {
    return JsonStruct<T>::Fields();
  } else if constexpr (HasIntrusiveJsonFieldsFn<T>) {
    return T::JsonFields();
  } else if constexpr (HasIntrusiveJsonFieldsVar<T>) {
    return T::kJsonFields;
  }
}

template <typename T>
struct IsOptional : std::false_type {
  using ValueType = T;
};

template <typename U>
struct IsOptional<std::optional<U>> : std::true_type {
  using ValueType = U;
};

template <typename T>
using UnwrapOptional = typename IsOptional<T>::ValueType;

template <typename T>
struct IsVector : std::false_type {
  using ElemType = void;
};

template <typename U, typename Alloc>
struct IsVector<std::vector<U, Alloc>> : std::true_type {
  using ElemType = U;
};

template <typename T>
struct IsStringMap : std::false_type {
  using MappedType = void;
};

template <typename V, typename Comp, typename Alloc>
struct IsStringMap<std::map<std::string, V, Comp, Alloc>> : std::true_type {
  using MappedType = V;
};

template <typename V, typename Hash, typename Eq, typename Alloc>
struct IsStringMap<std::unordered_map<std::string, V, Hash, Eq, Alloc>>
    : std::true_type {
  using MappedType = V;
};

template <typename T>
concept SignedIntType =
    std::signed_integral<T> && !std::same_as<T, bool> && !std::same_as<T, char>;

template <typename T>
concept UnsignedIntType = std::unsigned_integral<T> && !std::same_as<T, bool> &&
                          !std::same_as<T, char>;

template <typename T>
concept IntType = SignedIntType<T> || UnsignedIntType<T>;

struct PathNode {
  const PathNode* parent{nullptr};
  std::string_view key{};
  std::optional<std::size_t> index{};
};

std::string FormatPath(const PathNode* node);
std::string FieldErrorPrefix(const PathNode* path);
void RecordWarning(const DecodePolicy& policy, DecodeWarningKind kind,
                   const PathNode* path, std::string_view key,
                   std::string message);
Status CheckUnknownKeys(View obj, std::span<const std::string_view> known_keys,
                        const DecodePolicy& policy, const PathNode* path,
                        bool is_root);
void WriteSchemaType(Writer& writer, std::string_view type_name, bool nullable);

template <typename FieldT>
consteval bool ValidateSingleField(const FieldT& field) noexcept {
  if (field.key.empty()) {
    return false;
  }
  using BaseT = UnwrapOptional<typename FieldT::MemberType>;
  const FieldOptions& opts = field.options;
  if (opts.minimum.has_value() || opts.maximum.has_value()) {
    if constexpr (!IntType<BaseT>) {
      return false;
    }
    if (opts.minimum.has_value() && opts.maximum.has_value() &&
        *opts.minimum > *opts.maximum) {
      return false;
    }
  }
  if (opts.min_number.has_value() || opts.max_number.has_value()) {
    if constexpr (!std::floating_point<BaseT>) {
      return false;
    }
    if (opts.min_number.has_value() && opts.max_number.has_value() &&
        *opts.min_number > *opts.max_number) {
      return false;
    }
  }
  if (opts.min_items.has_value() || opts.max_items.has_value()) {
    if constexpr (!IsVector<BaseT>::value) {
      return false;
    }
    if (opts.min_items.has_value() && opts.max_items.has_value() &&
        *opts.min_items > *opts.max_items) {
      return false;
    }
  }
  if (opts.non_empty || !opts.allowed_values.empty()) {
    if constexpr (!std::same_as<BaseT, std::string>) {
      return false;
    }
  }
  return true;
}

template <typename BaseT>
Status CheckFieldConstraints(const BaseT& value, const FieldOptions& opts,
                             const PathNode* path) {
  if constexpr (SignedIntType<BaseT>) {
    const auto n = static_cast<std::int64_t>(value);
    if (opts.minimum.has_value() && n < *opts.minimum) {
      return Fail(ErrorCode::kInvalidArgument,
                  FieldErrorPrefix(path) +
                      "must be >= " + std::to_string(*opts.minimum));
    }
    if (opts.maximum.has_value() && n > *opts.maximum) {
      return Fail(ErrorCode::kInvalidArgument,
                  FieldErrorPrefix(path) +
                      "must be <= " + std::to_string(*opts.maximum));
    }
  } else if constexpr (UnsignedIntType<BaseT>) {
    const auto u = static_cast<std::uint64_t>(value);
    if (opts.minimum.has_value() && *opts.minimum > 0 &&
        u < static_cast<std::uint64_t>(*opts.minimum)) {
      return Fail(ErrorCode::kInvalidArgument,
                  FieldErrorPrefix(path) +
                      "must be >= " + std::to_string(*opts.minimum));
    }
    if (opts.maximum.has_value() &&
        (*opts.maximum < 0 || u > static_cast<std::uint64_t>(*opts.maximum))) {
      return Fail(ErrorCode::kInvalidArgument,
                  FieldErrorPrefix(path) +
                      "must be <= " + std::to_string(*opts.maximum));
    }
  } else if constexpr (std::floating_point<BaseT>) {
    const auto d = static_cast<double>(value);
    if (opts.min_number.has_value() && d < *opts.min_number) {
      return Fail(ErrorCode::kInvalidArgument,
                  FieldErrorPrefix(path) + "number below minimum");
    }
    if (opts.max_number.has_value() && d > *opts.max_number) {
      return Fail(ErrorCode::kInvalidArgument,
                  FieldErrorPrefix(path) + "number above maximum");
    }
  } else if constexpr (std::same_as<BaseT, std::string>) {
    if (opts.non_empty && value.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  FieldErrorPrefix(path) + "must be a non-empty string");
    }
    if (!opts.allowed_values.empty() &&
        std::ranges::find(opts.allowed_values, std::string_view{value}) ==
            opts.allowed_values.end()) {
      return Fail(
          ErrorCode::kInvalidArgument,
          FieldErrorPrefix(path) + "value '" + value + "' is not allowed");
    }
  } else if constexpr (IsVector<BaseT>::value) {
    if (opts.min_items.has_value() && value.size() < *opts.min_items) {
      return Fail(ErrorCode::kInvalidArgument,
                  FieldErrorPrefix(path) + "must contain at least " +
                      std::to_string(*opts.min_items) + " item(s)");
    }
    if (opts.max_items.has_value() && value.size() > *opts.max_items) {
      return Fail(ErrorCode::kInvalidArgument,
                  FieldErrorPrefix(path) + "must contain at most " +
                      std::to_string(*opts.max_items) + " item(s)");
    }
  }
  return Ok();
}

}  // namespace detail

template <typename T>
concept JsonWireStruct =
    (detail::HasJsonStructFieldsFn<T> || detail::HasIntrusiveJsonFieldsFn<T> ||
     detail::HasIntrusiveJsonFieldsVar<T>) &&
    detail::IsTuple<std::decay_t<decltype(detail::GetFieldTable<T>())>>::value;

template <typename T>
concept HasJsonValueCodec =
    requires(View view, T& out, Writer& writer, const T& val) {
      { JsonValueCodec<T>::Decode(view, out) } -> std::same_as<Status>;
      { JsonValueCodec<T>::Encode(writer, val) } -> std::same_as<void>;
    };

template <typename T>
concept HasCustomJsonSchema =
    HasJsonValueCodec<T> && requires(Writer& writer, const FieldOptions& opts) {
      { JsonValueCodec<T>::WriteSchema(writer, opts) } -> std::same_as<void>;
    };

template <JsonWireStruct T>
[[nodiscard]] consteval auto WireStructKeys() noexcept {
  constexpr auto kTable = detail::GetFieldTable<T>();
  constexpr std::size_t kCount = std::tuple_size_v<decltype(kTable)>;
  std::array<std::string_view, kCount> keys{};
  if constexpr (kCount > 0) {
    std::size_t idx = 0;
    std::apply([&](const auto&... field) { ((keys[idx++] = field.key), ...); },
               kTable);
  }
  return keys;
}

template <JsonWireStruct T>
[[nodiscard]] consteval bool IsValidWireStruct() noexcept {
  constexpr auto kTable = detail::GetFieldTable<T>();
  constexpr std::size_t kCount = std::tuple_size_v<decltype(kTable)>;
  if constexpr (kCount == 0) {
    return true;
  } else {
    std::array<std::string_view, kCount> keys{};
    std::size_t idx = 0;
    bool valid = true;
    std::apply(
        [&](const auto&... field) {
          (([&] {
             if (!detail::ValidateSingleField(field)) {
               valid = false;
             }
             keys[idx++] = field.key;
           }()),
           ...);
        },
        kTable);
    if (!valid) {
      return false;
    }
    for (std::size_t i = 0; i < kCount; ++i) {
      for (std::size_t j = i + 1; j < kCount; ++j) {
        if (keys[i] == keys[j]) {
          return false;
        }
      }
    }
    return true;
  }
}

namespace detail {

template <typename T>
bool IsEmptyValue(const T& value) noexcept {
  if constexpr (std::same_as<T, std::string> ||
                std::same_as<T, std::string_view> || IsVector<T>::value ||
                IsStringMap<T>::value) {
    return value.empty();
  } else if constexpr (std::same_as<T, RawJson>) {
    return value.str.empty();
  } else {
    return false;
  }
}

template <typename T>
Status DecodeValue(View view, T& out, const DecodePolicy& policy,
                   const PathNode* path, bool is_root);

template <typename T>
void EncodeValue(Writer& writer, const T& value);

template <typename MemberT>
void EncodeStructField(Writer& writer, std::string_view key,
                       const MemberT& value, const FieldOptions& options) {
  if constexpr (IsOptional<MemberT>::value) {
    if (!value.has_value()) {
      if (options.emit_null) {
        writer.NullField(key);
      }
      return;
    }
    if (options.omit_empty && IsEmptyValue(*value)) {
      return;
    }
    writer.Key(key);
    EncodeValue(writer, *value);
  } else {
    if (options.omit_empty && IsEmptyValue(value)) {
      return;
    }
    writer.Key(key);
    EncodeValue(writer, value);
  }
}

template <JsonWireStruct T>
void EncodeStructFields(Writer& writer, const T& value) {
  static_assert(IsValidWireStruct<T>(),
                "Wire Struct field descriptor table has empty or duplicate "
                "keys or invalid constraints");
  constexpr auto kTable = GetFieldTable<T>();
  std::apply(
      [&](const auto&... field) {
        ((EncodeStructField(writer, field.key, value.*(field.member),
                            field.options)),
         ...);
      },
      kTable);
}

template <typename T>
void EncodeValue(Writer& writer, const T& value) {
  if constexpr (HasJsonValueCodec<T>) {
    JsonValueCodec<T>::Encode(writer, value);
  } else if constexpr (IsOptional<T>::value) {
    if (value.has_value()) {
      EncodeValue(writer, *value);
    } else {
      writer.NullElem();
    }
  } else if constexpr (std::same_as<T, bool> || std::same_as<T, Value> ||
                       std::same_as<T, RawJson>) {
    writer.Elem(value);
  } else if constexpr (SignedIntType<T>) {
    writer.Elem(static_cast<std::int64_t>(value));
  } else if constexpr (UnsignedIntType<T>) {
    writer.Elem(static_cast<std::uint64_t>(value));
  } else if constexpr (std::floating_point<T>) {
    writer.Elem(static_cast<double>(value));
  } else if constexpr (std::same_as<T, std::string> ||
                       std::same_as<T, std::string_view>) {
    writer.Elem(std::string_view{value});
  } else if constexpr (IsVector<T>::value) {
    writer.BeginArray();
    for (const auto& item : value) {
      EncodeValue(writer, item);
    }
    writer.EndArray();
  } else if constexpr (IsStringMap<T>::value) {
    writer.BeginObject();
    for (const auto& [k, v] : value) {
      writer.Key(std::string_view{k});
      EncodeValue(writer, v);
    }
    writer.EndObject();
  } else if constexpr (JsonWireStruct<T>) {
    writer.BeginObject();
    EncodeStructFields(writer, value);
    writer.EndObject();
  } else {
    static_assert(sizeof(T) == 0, "unsupported type for pike::json::ToJson");
  }
}

template <typename T>
Status DecodeScalar(View view, T& out, const PathNode* path) {
  if constexpr (std::same_as<T, bool>) {
    const auto b = view.AsBool();
    if (!b.has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  FieldErrorPrefix(path) + "must be a boolean");
    }
    out = *b;
    return Ok();
  } else if constexpr (SignedIntType<T>) {
    const auto n = view.AsInt64();
    if (!n.has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  FieldErrorPrefix(path) + "must be an integer");
    }
    if constexpr (sizeof(T) < sizeof(std::int64_t)) {
      if (*n < static_cast<std::int64_t>(std::numeric_limits<T>::min()) ||
          *n > static_cast<std::int64_t>(std::numeric_limits<T>::max())) {
        return Fail(ErrorCode::kInvalidArgument,
                    FieldErrorPrefix(path) + "integer out of range");
      }
    }
    out = static_cast<T>(*n);
    return Ok();
  } else if constexpr (UnsignedIntType<T>) {
    const auto u = view.AsUint64();
    if (!u.has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  FieldErrorPrefix(path) + "must be a non-negative integer");
    }
    if constexpr (sizeof(T) < sizeof(std::uint64_t)) {
      if (*u > static_cast<std::uint64_t>(std::numeric_limits<T>::max())) {
        return Fail(ErrorCode::kInvalidArgument,
                    FieldErrorPrefix(path) + "integer out of range");
      }
    }
    out = static_cast<T>(*u);
    return Ok();
  } else if constexpr (std::floating_point<T>) {
    const auto d = view.AsDouble();
    if (!d.has_value() || !std::isfinite(*d)) {
      return Fail(ErrorCode::kInvalidArgument,
                  FieldErrorPrefix(path) + "must be a finite number");
    }
    out = static_cast<T>(*d);
    return Ok();
  } else if constexpr (std::same_as<T, std::string>) {
    const auto s = view.AsString();
    if (!s.has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  FieldErrorPrefix(path) + "must be a string");
    }
    out.assign(*s);
    return Ok();
  } else {
    static_assert(sizeof(T) == 0, "unsupported scalar type for FromJson");
  }
}

template <typename VecT>
Status DecodeVector(View view, VecT& out, const DecodePolicy& policy,
                    const PathNode* path) {
  if (!view.IsArray()) {
    return Fail(ErrorCode::kInvalidArgument,
                FieldErrorPrefix(path) + "must be an array");
  }
  using ElemT = typename IsVector<VecT>::ElemType;
  VecT items;
  items.reserve(view.Size());
  std::size_t idx = 0;
  for (auto it = view.ArrayIter(); it.Next(); ++idx) {
    const PathNode elem_path{.parent = path, .index = idx};
    ElemT elem{};
    Status st = DecodeValue(it.Value(), elem, policy, &elem_path, false);
    if (!st.has_value()) {
      if (policy.invalid_fields == InvalidFieldPolicy::kWarnAndKeepDefault) {
        RecordWarning(policy, DecodeWarningKind::kInvalidField, &elem_path, {},
                      std::move(st.error().message));
        continue;
      }
      return st;
    }
    items.push_back(std::move(elem));
  }
  out = std::move(items);
  return Ok();
}

template <typename MapT>
Status DecodeStringMap(View view, MapT& out, const DecodePolicy& policy,
                       const PathNode* path) {
  if (!view.IsObject()) {
    return Fail(ErrorCode::kInvalidArgument,
                FieldErrorPrefix(path) + "must be a JSON object");
  }
  using MappedT = typename IsStringMap<MapT>::MappedType;
  MapT entries = policy.merge_maps ? out : MapT{};
  for (auto it = view.ObjectIter(); it.Next();) {
    const std::string_view key = it.Key();
    const PathNode entry_path{.parent = path, .key = key};
    std::string key_str{key};
    MappedT mapped{};
    if (policy.merge_maps) {
      if (const auto existing = entries.find(key_str);
          existing != entries.end()) {
        mapped = existing->second;
      }
    }
    Status st = DecodeValue(it.Value(), mapped, policy, &entry_path, false);
    if (!st.has_value()) {
      if (policy.invalid_fields == InvalidFieldPolicy::kWarnAndKeepDefault) {
        RecordWarning(policy, DecodeWarningKind::kInvalidField, &entry_path,
                      key, std::move(st.error().message));
        continue;
      }
      return st;
    }
    entries.insert_or_assign(std::move(key_str), std::move(mapped));
  }
  out = std::move(entries);
  return Ok();
}

template <typename StructT, typename MemberT>
Status DecodeStructFieldStrict(View obj, StructT& out,
                               const FieldDescriptor<StructT, MemberT>& field,
                               const DecodePolicy& policy,
                               const PathNode* field_path) {
  const View val = obj.Find(field.key);
  if (!val) {
    if (field.options.required) {
      return Fail(ErrorCode::kInvalidArgument,
                  "missing required field '" + FormatPath(field_path) + "'");
    }
    return Ok();
  }

  MemberT& dest = out.*(field.member);
  if (field.custom_decode != nullptr) {
    Status st = field.custom_decode(val, dest);
    if (!st.has_value()) {
      const std::string prefix = FieldErrorPrefix(field_path);
      if (!prefix.empty()) {
        return Fail(st.error().code, prefix + st.error().message);
      }
    }
    return st;
  }
  if (val.IsNull()) {
    if constexpr (IsOptional<MemberT>::value) {
      if (field.options.required && !field.options.nullable) {
        return Fail(ErrorCode::kInvalidArgument,
                    FieldErrorPrefix(field_path) + "must not be null");
      }
      dest.reset();
      return Ok();
    } else if constexpr (std::same_as<MemberT, Value>) {
      dest = Value{Null{}};
      return Ok();
    } else if constexpr (std::same_as<MemberT, RawJson>) {
      dest = RawJson{"null"};
      return Ok();
    } else {
      if (!field.options.nullable) {
        return Fail(ErrorCode::kInvalidArgument,
                    FieldErrorPrefix(field_path) + "must not be null");
      }
      if constexpr (std::default_initializable<StructT>) {
        dest = StructT{}.*(field.member);
      } else {
        dest = MemberT{};
      }
      return Ok();
    }
  }

  if constexpr (IsOptional<MemberT>::value) {
    using InnerT = UnwrapOptional<MemberT>;
    InnerT candidate{};
    PIKE_TRY(DecodeValue(val, candidate, policy, field_path, false));
    PIKE_TRY(CheckFieldConstraints(candidate, field.options, field_path));
    dest = std::move(candidate);
    return Ok();
  } else if constexpr (JsonWireStruct<MemberT> || IsStringMap<MemberT>::value) {
    return DecodeValue(val, dest, policy, field_path, false);
  } else {
    MemberT candidate{};
    PIKE_TRY(DecodeValue(val, candidate, policy, field_path, false));
    PIKE_TRY(CheckFieldConstraints(candidate, field.options, field_path));
    dest = std::move(candidate);
    return Ok();
  }
}

template <typename StructT, typename MemberT>
Status DecodeStructField(View obj, StructT& out,
                         const FieldDescriptor<StructT, MemberT>& field,
                         const DecodePolicy& policy, const PathNode* path,
                         bool is_root) {
  if (is_root && policy.include_root_field != nullptr &&
      !policy.include_root_field(field.key)) {
    return Ok();
  }
  const PathNode field_path{.parent = path, .key = field.key};
  Status st = DecodeStructFieldStrict(obj, out, field, policy, &field_path);
  if (!st.has_value() &&
      policy.invalid_fields == InvalidFieldPolicy::kWarnAndKeepDefault) {
    RecordWarning(policy, DecodeWarningKind::kInvalidField, &field_path,
                  field.key, std::move(st.error().message));
    return Ok();
  }
  return st;
}

template <JsonWireStruct T>
Status DecodeStruct(View view, T& out, const DecodePolicy& policy,
                    const PathNode* path, bool is_root) {
  static_assert(IsValidWireStruct<T>(),
                "Wire Struct field descriptor table has empty or duplicate "
                "keys or invalid constraints");
  if (!view.IsObject()) {
    return Fail(ErrorCode::kInvalidArgument,
                FieldErrorPrefix(path) + "must be a JSON object");
  }

  constexpr auto kTable = GetFieldTable<T>();
  constexpr auto kKeys = WireStructKeys<T>();
  PIKE_TRY(CheckUnknownKeys(view, kKeys, policy, path, is_root));

  Status status = Ok();
  std::apply(
      [&](const auto&... field) {
        (([&] {
           if (!status.has_value()) {
             return;
           }
           status = DecodeStructField(view, out, field, policy, path, is_root);
         }()),
         ...);
      },
      kTable);
  return status;
}

template <typename T>
Status DecodeValue(View view, T& out, const DecodePolicy& policy,
                   const PathNode* path, bool is_root) {
  if constexpr (HasJsonValueCodec<T>) {
    Status st = JsonValueCodec<T>::Decode(view, out);
    if (!st.has_value()) {
      const std::string prefix = FieldErrorPrefix(path);
      if (!prefix.empty()) {
        return Fail(st.error().code, prefix + st.error().message);
      }
    }
    return st;
  } else if constexpr (IsOptional<T>::value) {
    if (view.IsNull()) {
      out.reset();
      return Ok();
    }
    using InnerT = UnwrapOptional<T>;
    InnerT inner{};
    PIKE_TRY(DecodeValue(view, inner, policy, path, is_root));
    out = std::move(inner);
    return Ok();
  } else if constexpr (std::same_as<T, Value>) {
    out = view.ToValue();
    return Ok();
  } else if constexpr (std::same_as<T, RawJson>) {
    out = RawJson{view.AsRawJson()};
    return Ok();
  } else if constexpr (IsVector<T>::value) {
    return DecodeVector(view, out, policy, path);
  } else if constexpr (IsStringMap<T>::value) {
    return DecodeStringMap(view, out, policy, path);
  } else if constexpr (JsonWireStruct<T>) {
    return DecodeStruct(view, out, policy, path, is_root);
  } else {
    return DecodeScalar(view, out, path);
  }
}

template <typename T>
void WriteValueSchema(Writer& writer, const FieldOptions& opts);

template <JsonWireStruct T>
void WriteStructSchemaBody(Writer& writer, const SchemaOptions& options,
                           bool is_root, const FieldOptions& outer_opts) {
  static_assert(IsValidWireStruct<T>(),
                "Wire Struct field descriptor table has empty or duplicate "
                "keys or invalid constraints");
  WriteSchemaType(writer, "object", !is_root && outer_opts.nullable);
  if (!is_root && !outer_opts.description.empty()) {
    writer.Field("description", outer_opts.description);
  }
  writer.BeginObject("properties");
  constexpr auto kTable = GetFieldTable<T>();
  std::vector<std::string_view> required;
  std::apply(
      [&](const auto&... field) {
        (([&] {
           if (is_root && options.include_root_field != nullptr &&
               !options.include_root_field(field.key)) {
             return;
           }
           writer.BeginObject(field.key);
           WriteValueSchema<UnwrapOptional<
               typename std::decay_t<decltype(field)>::MemberType>>(
               writer, field.options);
           writer.EndObject();
           if (field.options.required) {
             required.push_back(field.key);
           }
         }()),
         ...);
      },
      kTable);
  writer.EndObject();
  writer.BeginArray("required");
  for (const std::string_view req : required) {
    writer.Elem(req);
  }
  writer.EndArray();
  if (!is_root || !options.additional_properties) {
    writer.Field("additionalProperties", false);
  }
}

template <typename T>
void WriteValueSchema(Writer& writer, const FieldOptions& opts) {
  using BaseT = UnwrapOptional<T>;
  if constexpr (HasCustomJsonSchema<BaseT>) {
    JsonValueCodec<BaseT>::WriteSchema(writer, opts);
  } else if constexpr (std::same_as<BaseT, std::string>) {
    WriteSchemaType(writer, "string", opts.nullable);
    if (opts.non_empty) {
      writer.Field("minLength", std::uint64_t{1});
    }
    if (!opts.allowed_values.empty()) {
      writer.BeginArray("enum");
      for (const std::string_view allowed : opts.allowed_values) {
        writer.Elem(allowed);
      }
      writer.EndArray();
    }
    if (!opts.description.empty()) {
      writer.Field("description", opts.description);
    }
  } else if constexpr (std::same_as<BaseT, bool>) {
    WriteSchemaType(writer, "boolean", opts.nullable);
    if (!opts.description.empty()) {
      writer.Field("description", opts.description);
    }
  } else if constexpr (IntType<BaseT>) {
    WriteSchemaType(writer, "integer", opts.nullable);
    if (opts.minimum.has_value()) {
      writer.Field("minimum", *opts.minimum);
    }
    if (opts.maximum.has_value()) {
      writer.Field("maximum", *opts.maximum);
    }
    if (!opts.description.empty()) {
      writer.Field("description", opts.description);
    }
  } else if constexpr (std::floating_point<BaseT>) {
    WriteSchemaType(writer, "number", opts.nullable);
    if (opts.min_number.has_value()) {
      writer.Field("minimum", *opts.min_number);
    }
    if (opts.max_number.has_value()) {
      writer.Field("maximum", *opts.max_number);
    }
    if (!opts.description.empty()) {
      writer.Field("description", opts.description);
    }
  } else if constexpr (IsVector<BaseT>::value) {
    using ElemT = typename IsVector<BaseT>::ElemType;
    WriteSchemaType(writer, "array", opts.nullable);
    if (opts.min_items.has_value()) {
      writer.Field("minItems", static_cast<std::uint64_t>(*opts.min_items));
    }
    if (opts.max_items.has_value()) {
      writer.Field("maxItems", static_cast<std::uint64_t>(*opts.max_items));
    }
    if (!opts.description.empty()) {
      writer.Field("description", opts.description);
    }
    writer.BeginObject("items");
    WriteValueSchema<ElemT>(writer, FieldOptions{});
    writer.EndObject();
  } else if constexpr (IsStringMap<BaseT>::value) {
    using MappedT = typename IsStringMap<BaseT>::MappedType;
    WriteSchemaType(writer, "object", opts.nullable);
    if (!opts.description.empty()) {
      writer.Field("description", opts.description);
    }
    writer.BeginObject("additionalProperties");
    WriteValueSchema<MappedT>(writer, FieldOptions{});
    writer.EndObject();
  } else if constexpr (JsonWireStruct<BaseT>) {
    WriteStructSchemaBody<BaseT>(writer, SchemaOptions{}, false, opts);
  } else if constexpr (std::same_as<BaseT, Value> ||
                       std::same_as<BaseT, RawJson>) {
    if (!opts.description.empty()) {
      writer.Field("description", opts.description);
    }
  } else {
    static_assert(sizeof(BaseT) == 0,
                  "wire field type has no JSON Schema mapping (specialize "
                  "JsonValueCodec<T>::WriteSchema)");
  }
}

}  // namespace detail

template <typename T>
void ToJson(Writer& writer, const T& value) {
  detail::EncodeValue(writer, value);
}

template <JsonWireStruct T>
void ToJsonFields(Writer& writer, const T& value) {
  detail::EncodeStructFields(writer, value);
}

template <typename T>
void ToJsonField(Writer& writer, std::string_view key, const T& value) {
  writer.Key(key);
  detail::EncodeValue(writer, value);
}

template <typename T>
[[nodiscard]] std::string ToJsonString(const T& value) {
  Writer writer;
  ToJson(writer, value);
  return writer.Finish();
}

template <typename T>
[[nodiscard]] std::string ToPrettyJsonString(const T& value) {
  Writer writer;
  ToJson(writer, value);
  return writer.FinishPretty();
}

template <typename T>
[[nodiscard]] Status FromJson(View view, T& out,
                              const DecodePolicy& policy = {}) {
  return detail::DecodeValue(view, out, policy, nullptr, true);
}

template <typename T>
  requires std::default_initializable<T>
[[nodiscard]] Result<T> FromJson(View view, const DecodePolicy& policy = {}) {
  T out{};
  PIKE_TRY(FromJson(view, out, policy));
  return out;
}

template <typename T>
[[nodiscard]] Status FromJsonString(std::string_view raw, T& out,
                                    const DecodePolicy& policy = {}) {
  PIKE_ASSIGN_OR_RETURN(Doc doc, ParseDoc(raw));
  return FromJson(doc.Root(), out, policy);
}

template <typename T>
  requires std::default_initializable<T>
[[nodiscard]] Result<T> FromJsonString(std::string_view raw,
                                       const DecodePolicy& policy = {}) {
  PIKE_ASSIGN_OR_RETURN(Doc doc, ParseDoc(raw));
  return FromJson<T>(doc.Root(), policy);
}

template <JsonWireStruct T>
void WriteJsonSchema(Writer& writer, const SchemaOptions& options = {}) {
  writer.BeginObject();
  detail::WriteStructSchemaBody<T>(writer, options, true, FieldOptions{});
  writer.EndObject();
}

template <JsonWireStruct T>
[[nodiscard]] std::string BuildJsonSchema(const SchemaOptions& options = {}) {
  Writer writer;
  WriteJsonSchema<T>(writer, options);
  return writer.Finish();
}

}  // namespace pike::json
