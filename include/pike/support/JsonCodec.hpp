#pragma once

#include "pike/support/Json.hpp"
#include "pike/support/Result.hpp"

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
  bool allow_non_snake_case{false};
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
[[gnu::noinline]] Status FailField(const PathNode* path,
                                   std::string_view reason);
[[gnu::noinline]] Status FailMissingRequired(const PathNode* path);
[[gnu::noinline]] Status PrefixFieldError(Status st, const PathNode* path);
[[gnu::noinline]] Status HandleDecodeFailure(Status st,
                                             const DecodePolicy& policy,
                                             const PathNode* path,
                                             std::string_view key);
[[gnu::noinline]] void RecordWarning(const DecodePolicy& policy,
                                     DecodeWarningKind kind,
                                     const PathNode* path, std::string_view key,
                                     std::string message);
[[gnu::noinline]] Status CheckUnknownKeys(
    View obj, std::span<const std::string_view> known_keys,
    const DecodePolicy& policy, const PathNode* path, bool is_root);
[[gnu::noinline]] Status CheckSignedIntConstraints(std::int64_t n,
                                                   const FieldOptions& opts,
                                                   const PathNode* path);
[[gnu::noinline]] Status CheckUnsignedIntConstraints(std::uint64_t u,
                                                     const FieldOptions& opts,
                                                     const PathNode* path);
[[gnu::noinline]] Status CheckFloatConstraints(double d,
                                               const FieldOptions& opts,
                                               const PathNode* path);
[[gnu::noinline]] Status CheckStringConstraints(const std::string& value,
                                                const FieldOptions& opts,
                                                const PathNode* path);
[[gnu::noinline]] Status CheckArraySizeConstraints(std::size_t count,
                                                   const FieldOptions& opts,
                                                   const PathNode* path);
Status DecodeBoolScalar(View view, bool& out, const PathNode* path);
Status DecodeSignedIntScalar(View view, std::int64_t& out, std::int64_t min_v,
                             std::int64_t max_v, const PathNode* path);
Status DecodeUnsignedIntScalar(View view, std::uint64_t& out,
                               std::uint64_t max_v, const PathNode* path);
Status DecodeDoubleScalar(View view, double& out, const PathNode* path);
Status DecodeFloatScalar(View view, float& out, const PathNode* path);
Status DecodeStringScalar(View view, std::string& out, const PathNode* path);
void WriteSchemaType(Writer& writer, std::string_view type_name, bool nullable);
[[gnu::noinline]] void WriteStringSchema(Writer& writer,
                                         const FieldOptions& opts);
[[gnu::noinline]] void WriteBoolSchema(Writer& writer,
                                       const FieldOptions& opts);
[[gnu::noinline]] void WriteIntSchema(Writer& writer, const FieldOptions& opts);
[[gnu::noinline]] void WriteNumberSchema(Writer& writer,
                                         const FieldOptions& opts);
[[gnu::noinline]] void WriteArraySchemaHeader(Writer& writer,
                                              const FieldOptions& opts);
[[gnu::noinline]] void WriteMapSchemaHeader(Writer& writer,
                                            const FieldOptions& opts);
[[gnu::noinline]] void WriteStructSchemaHeader(Writer& writer, bool is_root,
                                               const FieldOptions& outer_opts);
[[gnu::noinline]] void WriteStructSchemaFooter(
    Writer& writer, std::span<const std::string_view> required, bool is_root,
    const SchemaOptions& options);

template <typename T>
consteval bool StructAllowsNonSnakeCase() noexcept {
  if constexpr (requires {
                  {
                    JsonStruct<T>::kAllowNonSnakeCase
                  } -> std::convertible_to<bool>;
                }) {
    return static_cast<bool>(JsonStruct<T>::kAllowNonSnakeCase);
  } else if constexpr (requires {
                         { T::kAllowNonSnakeCase } -> std::convertible_to<bool>;
                       }) {
    return static_cast<bool>(T::kAllowNonSnakeCase);
  } else {
    return false;
  }
}

[[nodiscard]] consteval bool IsSnakeCaseKey(std::string_view key) noexcept {
  if (key.empty()) {
    return false;
  }
  const unsigned char first = static_cast<unsigned char>(key.front());
  if (first < 'a' || first > 'z') {
    return false;
  }
  if (key.back() == '_') {
    return false;
  }
  bool prev_underscore = false;
  for (const char ch : key) {
    const unsigned char c = static_cast<unsigned char>(ch);
    const bool lower = (c >= 'a' && c <= 'z');
    const bool digit = (c >= '0' && c <= '9');
    if (ch == '_') {
      if (prev_underscore) {
        return false;
      }
      prev_underscore = true;
    } else if (lower || digit) {
      prev_underscore = false;
    } else {
      return false;
    }
  }
  return true;
}

template <typename FieldT>
consteval bool ValidateSingleField(const FieldT& field,
                                   bool allow_non_snake_case) noexcept {
  if (field.key.empty()) {
    return false;
  }
  if (!allow_non_snake_case && !field.options.allow_non_snake_case &&
      !IsSnakeCaseKey(field.key)) {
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

constexpr FieldOptions kDefaultFieldOptions{};

consteval bool HasDecodeOptions(const FieldOptions& opts) noexcept {
  return opts.required || opts.nullable || opts.non_empty ||
         opts.minimum.has_value() || opts.maximum.has_value() ||
         opts.min_number.has_value() || opts.max_number.has_value() ||
         opts.min_items.has_value() || opts.max_items.has_value() ||
         !opts.allowed_values.empty();
}

template <typename BaseT>
Status CheckFieldConstraints(const BaseT& value, const FieldOptions& opts,
                             const PathNode* path) {
  if constexpr (SignedIntType<BaseT>) {
    return CheckSignedIntConstraints(static_cast<std::int64_t>(value), opts,
                                     path);
  } else if constexpr (UnsignedIntType<BaseT>) {
    return CheckUnsignedIntConstraints(static_cast<std::uint64_t>(value), opts,
                                       path);
  } else if constexpr (std::floating_point<BaseT>) {
    return CheckFloatConstraints(static_cast<double>(value), opts, path);
  } else if constexpr (std::same_as<BaseT, std::string>) {
    return CheckStringConstraints(value, opts, path);
  } else if constexpr (IsVector<BaseT>::value) {
    return CheckArraySizeConstraints(value.size(), opts, path);
  } else {
    (void)value;
    (void)opts;
    (void)path;
    return Ok();
  }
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
    constexpr bool kAllowNonSnakeCase = detail::StructAllowsNonSnakeCase<T>();
    // NOTE: expand over std::get on the constexpr table instead of
    // std::apply pack parameters; GCC <= 14 rejects passing pack lambda
    // parameters to consteval callees ("not a constant expression").
    return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
      const bool valid = (... && detail::ValidateSingleField(
                                     std::get<Is>(kTable), kAllowNonSnakeCase));
      if (!valid) {
        return false;
      }
      const std::array<std::string_view, kCount> keys{
          std::get<Is>(kTable).key...};
      for (std::size_t i = 0; i < kCount; ++i) {
        for (std::size_t j = i + 1; j < kCount; ++j) {
          if (keys[i] == keys[j]) {
            return false;
          }
        }
      }
      return true;
    }(std::make_index_sequence<kCount>{});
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
    return DecodeBoolScalar(view, out, path);
  } else if constexpr (SignedIntType<T>) {
    std::int64_t n = 0;
    PIKE_TRY(DecodeSignedIntScalar(
        view, n, static_cast<std::int64_t>(std::numeric_limits<T>::min()),
        static_cast<std::int64_t>(std::numeric_limits<T>::max()), path));
    out = static_cast<T>(n);
    return Ok();
  } else if constexpr (UnsignedIntType<T>) {
    std::uint64_t u = 0;
    PIKE_TRY(DecodeUnsignedIntScalar(
        view, u, static_cast<std::uint64_t>(std::numeric_limits<T>::max()),
        path));
    out = static_cast<T>(u);
    return Ok();
  } else if constexpr (std::same_as<T, float>) {
    return DecodeFloatScalar(view, out, path);
  } else if constexpr (std::floating_point<T>) {
    double d = 0.0;
    PIKE_TRY(DecodeDoubleScalar(view, d, path));
    const auto narrowed = static_cast<T>(d);
    if (!std::isfinite(narrowed)) {
      return FailField(path, "number out of range");
    }
    out = narrowed;
    return Ok();
  } else if constexpr (std::same_as<T, std::string>) {
    return DecodeStringScalar(view, out, path);
  } else {
    static_assert(sizeof(T) == 0, "unsupported scalar type for FromJson");
  }
}

template <typename VecT>
Status DecodeVector(View view, VecT& out, const DecodePolicy& policy,
                    const PathNode* path) {
  if (!view.IsArray()) {
    return FailField(path, "must be an array");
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
      Status handled = HandleDecodeFailure(std::move(st), policy, &elem_path,
                                           std::string_view{});
      if (!handled.has_value()) {
        return handled;
      }
      continue;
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
    return FailField(path, "must be a JSON object");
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
      Status handled =
          HandleDecodeFailure(std::move(st), policy, &entry_path, key);
      if (!handled.has_value()) {
        return handled;
      }
      continue;
    }
    entries.insert_or_assign(std::move(key_str), std::move(mapped));
  }
  out = std::move(entries);
  return Ok();
}

template <typename MemberT>
Status DecodeTypedFieldStrict(View obj, MemberT& dest, std::string_view key,
                              const FieldOptions& options,
                              Status (*custom_decode)(View, MemberT&),
                              const DecodePolicy& policy,
                              const PathNode* field_path) {
  const View val = obj.Find(key);
  if (!val) {
    if (options.required) {
      return FailMissingRequired(field_path);
    }
    return Ok();
  }

  if (custom_decode != nullptr) {
    Status st = custom_decode(val, dest);
    if (!st.has_value()) {
      return PrefixFieldError(std::move(st), field_path);
    }
    return Ok();
  }
  if (val.IsNull()) {
    if constexpr (IsOptional<MemberT>::value) {
      if (options.required && !options.nullable) {
        return FailField(field_path, "must not be null");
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
      if (!options.nullable) {
        return FailField(field_path, "must not be null");
      }
      dest = MemberT{};
      return Ok();
    }
  }

  if constexpr (IsOptional<MemberT>::value) {
    using InnerT = UnwrapOptional<MemberT>;
    InnerT candidate{};
    PIKE_TRY(DecodeValue(val, candidate, policy, field_path, false));
    PIKE_TRY(CheckFieldConstraints(candidate, options, field_path));
    dest = std::move(candidate);
    return Ok();
  } else if constexpr (JsonWireStruct<MemberT> || IsStringMap<MemberT>::value) {
    return DecodeValue(val, dest, policy, field_path, false);
  } else {
    MemberT candidate{};
    PIKE_TRY(DecodeValue(val, candidate, policy, field_path, false));
    PIKE_TRY(CheckFieldConstraints(candidate, options, field_path));
    dest = std::move(candidate);
    return Ok();
  }
}

template <typename MemberT>
[[gnu::noinline]] Status DecodeTypedField(
    View obj, MemberT& dest, std::string_view key, const FieldOptions& options,
    Status (*custom_decode)(View, MemberT&), const DecodePolicy& policy,
    const PathNode* path, bool is_root) {
  if (is_root && policy.include_root_field != nullptr &&
      !policy.include_root_field(key)) {
    return Ok();
  }
  const PathNode field_path{.parent = path, .key = key};
  Status st = DecodeTypedFieldStrict(obj, dest, key, options, custom_decode,
                                     policy, &field_path);
  if (!st.has_value()) {
    return HandleDecodeFailure(std::move(st), policy, &field_path, key);
  }
  return Ok();
}

template <JsonWireStruct T>
Status DecodeStruct(View view, T& out, const DecodePolicy& policy,
                    const PathNode* path, bool is_root) {
  static_assert(IsValidWireStruct<T>(),
                "Wire Struct field descriptor table has empty or duplicate "
                "keys or invalid constraints");
  if (!view.IsObject()) {
    return FailField(path, "must be a JSON object");
  }

  constexpr auto kTable = GetFieldTable<T>();
  constexpr auto kKeys = WireStructKeys<T>();
  PIKE_TRY(CheckUnknownKeys(view, kKeys, policy, path, is_root));

  constexpr std::size_t kCount = std::tuple_size_v<decltype(kTable)>;
  Status status = Ok();
  [&]<std::size_t... Is>(std::index_sequence<Is...>) {
    (([&] {
       if (!status.has_value()) {
         return;
       }
       constexpr auto kField = std::get<Is>(kTable);
       using MemberT = typename decltype(kField)::MemberType;
       if constexpr (kField.options.nullable &&
                     kField.custom_decode == nullptr &&
                     !IsOptional<MemberT>::value &&
                     !std::same_as<MemberT, Value> &&
                     !std::same_as<MemberT, RawJson> &&
                     std::default_initializable<T>) {
         if (!is_root || policy.include_root_field == nullptr ||
             policy.include_root_field(kField.key)) {
           if (const View val = view.Find(kField.key); val && val.IsNull()) {
             out.*(kField.member) = T{}.*(kField.member);
             return;
           }
         }
       }
       if constexpr (HasDecodeOptions(kField.options)) {
         constexpr FieldOptions kDecodeOpts{
             .required = kField.options.required,
             .nullable = kField.options.nullable,
             .non_empty = kField.options.non_empty,
             .minimum = kField.options.minimum,
             .maximum = kField.options.maximum,
             .min_number = kField.options.min_number,
             .max_number = kField.options.max_number,
             .min_items = kField.options.min_items,
             .max_items = kField.options.max_items,
             .allowed_values = kField.options.allowed_values,
         };
         status = DecodeTypedField(view, out.*(kField.member), kField.key,
                                   kDecodeOpts, kField.custom_decode, policy,
                                   path, is_root);
       } else {
         status = DecodeTypedField(view, out.*(kField.member), kField.key,
                                   kDefaultFieldOptions, kField.custom_decode,
                                   policy, path, is_root);
       }
     }()),
     ...);
  }(std::make_index_sequence<kCount>{});
  return status;
}

template <typename T>
Status DecodeValue(View view, T& out, const DecodePolicy& policy,
                   const PathNode* path, bool is_root) {
  if constexpr (HasJsonValueCodec<T>) {
    Status st = JsonValueCodec<T>::Decode(view, out);
    if (!st.has_value()) {
      return PrefixFieldError(std::move(st), path);
    }
    return Ok();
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
  WriteStructSchemaHeader(writer, is_root, outer_opts);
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
  WriteStructSchemaFooter(writer, required, is_root, options);
}

template <typename T>
void WriteValueSchema(Writer& writer, const FieldOptions& opts) {
  using BaseT = UnwrapOptional<T>;
  if constexpr (HasCustomJsonSchema<BaseT>) {
    JsonValueCodec<BaseT>::WriteSchema(writer, opts);
  } else if constexpr (std::same_as<BaseT, std::string>) {
    WriteStringSchema(writer, opts);
  } else if constexpr (std::same_as<BaseT, bool>) {
    WriteBoolSchema(writer, opts);
  } else if constexpr (IntType<BaseT>) {
    WriteIntSchema(writer, opts);
  } else if constexpr (std::floating_point<BaseT>) {
    WriteNumberSchema(writer, opts);
  } else if constexpr (IsVector<BaseT>::value) {
    using ElemT = typename IsVector<BaseT>::ElemType;
    WriteArraySchemaHeader(writer, opts);
    WriteValueSchema<ElemT>(writer, FieldOptions{});
    writer.EndObject();
  } else if constexpr (IsStringMap<BaseT>::value) {
    using MappedT = typename IsStringMap<BaseT>::MappedType;
    WriteMapSchemaHeader(writer, opts);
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
