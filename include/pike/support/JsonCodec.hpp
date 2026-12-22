#pragma once

#include "pike/support/Json.hpp"
#include "pike/support/Result.hpp"

#include <array>
#include <bit>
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

inline constexpr std::uint8_t kFlagRequired = 1U << 0;
inline constexpr std::uint8_t kFlagNullable = 1U << 1;
inline constexpr std::uint8_t kFlagEmitNull = 1U << 2;
inline constexpr std::uint8_t kFlagOmitEmpty = 1U << 3;
inline constexpr std::uint8_t kFlagNonEmpty = 1U << 4;

enum class FieldTag : std::uint8_t {
  kCustom = 0,
  kBool,
  kOptBool,
  kInt32,
  kOptInt32,
  kInt64,
  kOptInt64,
  kUint32,
  kOptUint32,
  kUint64,
  kOptUint64,
  kDouble,
  kOptDouble,
  kFloat,
  kOptFloat,
  kString,
  kOptString,
  kValue,
  kOptValue,
  kRawJson,
  kOptRawJson,
  kVecString,
  kOptVecString,
  kMapStringString,
  kOptMapStringString,
};

struct CompactEncodeField {
  const char* key_data{nullptr};
  std::uint16_t key_len{0};
  FieldTag tag{FieldTag::kCustom};
  std::uint8_t flags{0};
  void (*custom_encode)(Writer&, const void*, std::string_view,
                        std::uint8_t flags){nullptr};
};

struct CompactDecodeField {
  const char* key_data{nullptr};
  std::uint16_t key_len{0};
  FieldTag tag{FieldTag::kCustom};
  std::uint8_t flags{0};
  Status (*custom_decode)(View, void*, const FieldOptions*, const DecodePolicy&,
                          const PathNode*, std::uint8_t flags){nullptr};
  const FieldOptions* extras{nullptr};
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
[[gnu::noinline]] void EncodeStructByTable(
    Writer& writer, const void* obj, std::span<const CompactEncodeField> fields,
    const std::uint32_t* offsets);
[[gnu::noinline]] Status DecodeStructByTable(
    View view, void* obj, std::span<const CompactDecodeField> fields,
    const std::uint32_t* offsets, const DecodePolicy& policy,
    const PathNode* path, bool is_root);
using DecodeArrayElemFn = Status (*)(View elem_view, void* ctx,
                                     const DecodePolicy& policy,
                                     const PathNode* elem_path);
using DecodeObjectEntryFn = Status (*)(std::string_view key, View val_view,
                                       void* ctx, const DecodePolicy& policy,
                                       const PathNode* entry_path);
[[gnu::noinline]] Status DecodeArrayByCallback(View view,
                                               const DecodePolicy& policy,
                                               const PathNode* path, void* ctx,
                                               DecodeArrayElemFn decode_elem);
[[gnu::noinline]] Status DecodeObjectByCallback(
    View view, const DecodePolicy& policy, const PathNode* path, void* ctx,
    DecodeObjectEntryFn decode_entry);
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

consteval bool HasDecodeExtras(const FieldOptions& opts) noexcept {
  return opts.minimum.has_value() || opts.maximum.has_value() ||
         opts.min_number.has_value() || opts.max_number.has_value() ||
         opts.min_items.has_value() || opts.max_items.has_value() ||
         !opts.allowed_values.empty();
}

consteval std::uint8_t PackEncodeFlags(const FieldOptions& opts) noexcept {
  std::uint8_t f = 0;
  if (opts.emit_null) {
    f |= kFlagEmitNull;
  }
  if (opts.omit_empty) {
    f |= kFlagOmitEmpty;
  }
  return f;
}

consteval std::uint8_t PackDecodeFlags(const FieldOptions& opts) noexcept {
  std::uint8_t f = 0;
  if (opts.required) {
    f |= kFlagRequired;
  }
  if (opts.nullable) {
    f |= kFlagNullable;
  }
  if (opts.non_empty) {
    f |= kFlagNonEmpty;
  }
  return f;
}

template <typename BaseT>
Status CheckFieldConstraints(const BaseT& value, const FieldOptions* opts,
                             std::uint8_t flags, const PathNode* path) {
  if constexpr (SignedIntType<BaseT>) {
    if (opts != nullptr) {
      return CheckSignedIntConstraints(static_cast<std::int64_t>(value), *opts,
                                       path);
    }
    return Ok();
  } else if constexpr (UnsignedIntType<BaseT>) {
    if (opts != nullptr) {
      return CheckUnsignedIntConstraints(static_cast<std::uint64_t>(value),
                                         *opts, path);
    }
    return Ok();
  } else if constexpr (std::floating_point<BaseT>) {
    if (opts != nullptr) {
      return CheckFloatConstraints(static_cast<double>(value), *opts, path);
    }
    return Ok();
  } else if constexpr (std::same_as<BaseT, std::string>) {
    if ((flags & kFlagNonEmpty) != 0U && value.empty()) {
      return FailField(path, "must be a non-empty string");
    }
    if (opts != nullptr) {
      return CheckStringConstraints(value, *opts, path);
    }
    return Ok();
  } else if constexpr (IsVector<BaseT>::value) {
    if (opts != nullptr) {
      return CheckArraySizeConstraints(value.size(), *opts, path);
    }
    return Ok();
  } else {
    (void)value;
    (void)opts;
    (void)flags;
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
  constexpr std::size_t kCount =
      std::tuple_size_v<decltype(detail::GetFieldTable<T>())>;
  return []<std::size_t... Is>(std::index_sequence<Is...>) consteval {
    return std::array<std::string_view, kCount>{
        std::get<Is>(detail::GetFieldTable<T>()).key...};
  }(std::make_index_sequence<kCount>{});
}

template <JsonWireStruct T>
[[nodiscard]] consteval bool IsValidWireStruct() noexcept {
  constexpr std::size_t kCount =
      std::tuple_size_v<decltype(detail::GetFieldTable<T>())>;
  if constexpr (kCount == 0) {
    return true;
  } else {
    constexpr bool kAllowNonSnakeCase = detail::StructAllowsNonSnakeCase<T>();
    return []<std::size_t... Is>(std::index_sequence<Is...>) consteval {
      const bool valid = (... && detail::ValidateSingleField(
                                     std::get<Is>(detail::GetFieldTable<T>()),
                                     kAllowNonSnakeCase));
      if (!valid) {
        return false;
      }
      const std::array<std::string_view, kCount> keys{
          std::get<Is>(detail::GetFieldTable<T>()).key...};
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
consteval FieldTag ClassifyFieldTag() noexcept {
  // Custom-codec types and unclassified types both fall back to kCustom.
  // NOLINTNEXTLINE(bugprone-branch-clone)
  if constexpr (HasJsonValueCodec<T> || HasJsonValueCodec<UnwrapOptional<T>>) {
    return FieldTag::kCustom;
  } else if constexpr (std::same_as<T, bool>) {
    return FieldTag::kBool;
  } else if constexpr (std::same_as<T, std::optional<bool>>) {
    return FieldTag::kOptBool;
  } else if constexpr (std::same_as<T, std::int32_t>) {
    return FieldTag::kInt32;
  } else if constexpr (std::same_as<T, std::optional<std::int32_t>>) {
    return FieldTag::kOptInt32;
  } else if constexpr (std::same_as<T, std::int64_t>) {
    return FieldTag::kInt64;
  } else if constexpr (std::same_as<T, std::optional<std::int64_t>>) {
    return FieldTag::kOptInt64;
  } else if constexpr (std::same_as<T, std::uint32_t>) {
    return FieldTag::kUint32;
  } else if constexpr (std::same_as<T, std::optional<std::uint32_t>>) {
    return FieldTag::kOptUint32;
  } else if constexpr (std::same_as<T, std::uint64_t>) {
    return FieldTag::kUint64;
  } else if constexpr (std::same_as<T, std::optional<std::uint64_t>>) {
    return FieldTag::kOptUint64;
  } else if constexpr (std::same_as<T, double>) {
    return FieldTag::kDouble;
  } else if constexpr (std::same_as<T, std::optional<double>>) {
    return FieldTag::kOptDouble;
  } else if constexpr (std::same_as<T, float>) {
    return FieldTag::kFloat;
  } else if constexpr (std::same_as<T, std::optional<float>>) {
    return FieldTag::kOptFloat;
  } else if constexpr (std::same_as<T, std::string>) {
    return FieldTag::kString;
  } else if constexpr (std::same_as<T, std::optional<std::string>>) {
    return FieldTag::kOptString;
  } else if constexpr (std::same_as<T, Value>) {
    return FieldTag::kValue;
  } else if constexpr (std::same_as<T, std::optional<Value>>) {
    return FieldTag::kOptValue;
  } else if constexpr (std::same_as<T, RawJson>) {
    return FieldTag::kRawJson;
  } else if constexpr (std::same_as<T, std::optional<RawJson>>) {
    return FieldTag::kOptRawJson;
  } else if constexpr (std::same_as<T, std::vector<std::string>>) {
    return FieldTag::kVecString;
  } else if constexpr (std::same_as<T,
                                    std::optional<std::vector<std::string>>>) {
    return FieldTag::kOptVecString;
  } else if constexpr (std::same_as<T, std::map<std::string, std::string>>) {
    return FieldTag::kMapStringString;
  } else if constexpr (std::same_as<
                           T,
                           std::optional<std::map<std::string, std::string>>>) {
    return FieldTag::kOptMapStringString;
  } else {
    return FieldTag::kCustom;
  }
}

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
void EncodeCustomFieldThunk(Writer& writer, const void* field_ptr,
                            std::string_view key, std::uint8_t flags) {
  const auto& value = *static_cast<const MemberT*>(field_ptr);
  if constexpr (IsOptional<MemberT>::value) {
    if (!value.has_value()) {
      if ((flags & kFlagEmitNull) != 0U) {
        writer.NullField(key);
      }
      return;
    }
    if ((flags & kFlagOmitEmpty) != 0U && IsEmptyValue(*value)) {
      return;
    }
    writer.Key(key);
    EncodeValue(writer, *value);
  } else {
    if ((flags & kFlagOmitEmpty) != 0U && IsEmptyValue(value)) {
      return;
    }
    writer.Key(key);
    EncodeValue(writer, value);
  }
}

template <typename StructT, typename MemberT>
inline std::uint32_t MemberByteOffset(MemberT StructT::* member) noexcept {
  static_assert(sizeof(member) == sizeof(std::ptrdiff_t));
  return static_cast<std::uint32_t>(std::bit_cast<std::ptrdiff_t>(member));
}

template <JsonWireStruct T, std::size_t I>
inline std::uint32_t FieldOffsetAt() noexcept {
  constexpr auto kMember = std::get<I>(GetFieldTable<T>()).member;
  return MemberByteOffset(kMember);
}

template <JsonWireStruct T>
const std::uint32_t* StructOffsets() noexcept {
  constexpr std::size_t kCount =
      std::tuple_size_v<decltype(GetFieldTable<T>())>;
  if constexpr (kCount == 0) {
    return nullptr;
  } else {
    static const std::array<std::uint32_t, kCount> kOffsets =
        []<std::size_t... Is>(std::index_sequence<Is...>) {
          return std::array<std::uint32_t, kCount>{FieldOffsetAt<T, Is>()...};
        }(std::make_index_sequence<kCount>{});
    return kOffsets.data();
  }
}

template <JsonWireStruct T, std::size_t I>
consteval CompactEncodeField MakeCompactEncodeField() noexcept {
  constexpr auto kField = std::get<I>(GetFieldTable<T>());
  using MemberT = typename decltype(kField)::MemberType;
  constexpr FieldTag kTag = ClassifyFieldTag<MemberT>();
  return CompactEncodeField{
      .key_data = kField.key.data(),
      .key_len = static_cast<std::uint16_t>(kField.key.size()),
      .tag = kTag,
      .flags = PackEncodeFlags(kField.options),
      .custom_encode = (kTag == FieldTag::kCustom)
                           ? &EncodeCustomFieldThunk<MemberT>
                           : nullptr,
  };
}

template <JsonWireStruct T>
struct StructEncodeTable {
  static constexpr std::size_t kCount =
      std::tuple_size_v<decltype(GetFieldTable<T>())>;
  static constexpr auto kFields =
      []<std::size_t... Is>(std::index_sequence<Is...>) consteval {
        return std::array<CompactEncodeField, kCount>{
            MakeCompactEncodeField<T, Is>()...};
      }(std::make_index_sequence<kCount>{});
};

template <JsonWireStruct T>
void EncodeStructFields(Writer& writer, const T& value) {
  static_assert(IsValidWireStruct<T>(),
                "Wire Struct field descriptor table has empty or duplicate "
                "keys or invalid constraints");
  if constexpr (StructEncodeTable<T>::kCount > 0) {
    EncodeStructByTable(writer, &value, StructEncodeTable<T>::kFields,
                        StructOffsets<T>());
  }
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
  using ElemT = typename IsVector<VecT>::ElemType;
  VecT items;
  if (view.IsArray()) {
    items.reserve(view.Size());
  }
  PIKE_TRY(DecodeArrayByCallback(
      view, policy, path, &items,
      [](View elem_view, void* ctx, const DecodePolicy& pol,
         const PathNode* elem_path) -> Status {
        ElemT elem{};
        PIKE_TRY(DecodeValue(elem_view, elem, pol, elem_path, false));
        static_cast<VecT*>(ctx)->push_back(std::move(elem));
        return Ok();
      }));
  out = std::move(items);
  return Ok();
}

template <typename MapT>
Status DecodeStringMap(View view, MapT& out, const DecodePolicy& policy,
                       const PathNode* path) {
  using MappedT = typename IsStringMap<MapT>::MappedType;
  MapT entries = (policy.merge_maps && view.IsObject()) ? out : MapT{};
  PIKE_TRY(DecodeObjectByCallback(
      view, policy, path, &entries,
      [](std::string_view key, View val_view, void* ctx,
         const DecodePolicy& pol, const PathNode* entry_path) -> Status {
        auto& map = *static_cast<MapT*>(ctx);
        std::string key_str{key};
        MappedT mapped{};
        if (pol.merge_maps) {
          if (const auto existing = map.find(key_str); existing != map.end()) {
            mapped = existing->second;
          }
        }
        PIKE_TRY(DecodeValue(val_view, mapped, pol, entry_path, false));
        map.insert_or_assign(std::move(key_str), std::move(mapped));
        return Ok();
      }));
  out = std::move(entries);
  return Ok();
}

template <typename MemberT>
Status DecodeCustomFieldThunk(View val, void* field_ptr,
                              const FieldOptions* extras,
                              const DecodePolicy& policy,
                              const PathNode* field_path, std::uint8_t flags) {
  auto& dest = *static_cast<MemberT*>(field_ptr);
  if (val.IsNull()) {
    if constexpr (IsOptional<MemberT>::value) {
      if ((flags & kFlagRequired) != 0U && (flags & kFlagNullable) == 0U) {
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
      if ((flags & kFlagNullable) == 0U) {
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
    PIKE_TRY(CheckFieldConstraints(candidate, extras, flags, field_path));
    dest = std::move(candidate);
    return Ok();
  } else if constexpr (JsonWireStruct<MemberT> || IsStringMap<MemberT>::value) {
    return DecodeValue(val, dest, policy, field_path, false);
  } else {
    MemberT candidate{};
    PIKE_TRY(DecodeValue(val, candidate, policy, field_path, false));
    PIKE_TRY(CheckFieldConstraints(candidate, extras, flags, field_path));
    dest = std::move(candidate);
    return Ok();
  }
}

template <typename MemberT, Status (*CustomDecodeFn)(View, MemberT&)>
Status DecodeUserCustomFieldThunk(View val, void* field_ptr,
                                  const FieldOptions* /*extras*/,
                                  const DecodePolicy& /*policy*/,
                                  const PathNode* field_path,
                                  std::uint8_t /*flags*/) {
  Status st = CustomDecodeFn(val, *static_cast<MemberT*>(field_ptr));
  if (!st.has_value()) {
    return PrefixFieldError(std::move(st), field_path);
  }
  return Ok();
}

template <JsonWireStruct T, std::size_t I>
Status DecodeNullableResetFieldThunk(View val, void* field_ptr,
                                     const FieldOptions* extras,
                                     const DecodePolicy& policy,
                                     const PathNode* field_path,
                                     std::uint8_t flags) {
  constexpr auto kField = std::get<I>(GetFieldTable<T>());
  using MemberT = typename decltype(kField)::MemberType;
  if (val.IsNull()) {
    *static_cast<MemberT*>(field_ptr) = T{}.*(kField.member);
    return Ok();
  }
  return DecodeCustomFieldThunk<MemberT>(val, field_ptr, extras, policy,
                                         field_path, flags);
}

template <JsonWireStruct T, std::size_t I>
struct FieldExtrasHolder {
  static constexpr FieldOptions kValue = []() consteval {
    constexpr auto kOpts = std::get<I>(GetFieldTable<T>()).options;
    return FieldOptions{
        .required = kOpts.required,
        .nullable = kOpts.nullable,
        .non_empty = kOpts.non_empty,
        .minimum = kOpts.minimum,
        .maximum = kOpts.maximum,
        .min_number = kOpts.min_number,
        .max_number = kOpts.max_number,
        .min_items = kOpts.min_items,
        .max_items = kOpts.max_items,
        .allowed_values = kOpts.allowed_values,
    };
  }();
};

template <JsonWireStruct T, std::size_t I>
consteval CompactDecodeField MakeCompactDecodeField() noexcept {
  constexpr auto kField = std::get<I>(GetFieldTable<T>());
  using MemberT = typename decltype(kField)::MemberType;
  constexpr bool kHasCustomDecode = (kField.custom_decode != nullptr);
  constexpr bool kNeedsNullableReset =
      kField.options.nullable && !kHasCustomDecode &&
      !IsOptional<MemberT>::value && !std::same_as<MemberT, Value> &&
      !std::same_as<MemberT, RawJson> && std::default_initializable<T>;
  constexpr FieldTag kTag = (kHasCustomDecode || kNeedsNullableReset)
                                ? FieldTag::kCustom
                                : ClassifyFieldTag<MemberT>();
  const FieldOptions* extras = nullptr;
  if constexpr (!kHasCustomDecode && HasDecodeExtras(kField.options)) {
    extras = &FieldExtrasHolder<T, I>::kValue;
  }
  CompactDecodeField entry{
      .key_data = kField.key.data(),
      .key_len = static_cast<std::uint16_t>(kField.key.size()),
      .tag = kTag,
      .flags = PackDecodeFlags(kField.options),
      .custom_decode = nullptr,
      .extras = extras,
  };
  if constexpr (kHasCustomDecode) {
    entry.custom_decode =
        &DecodeUserCustomFieldThunk<MemberT, kField.custom_decode>;
  } else if constexpr (kNeedsNullableReset) {
    entry.custom_decode = &DecodeNullableResetFieldThunk<T, I>;
  } else if constexpr (kTag == FieldTag::kCustom) {
    entry.custom_decode = &DecodeCustomFieldThunk<MemberT>;
  }
  return entry;
}

template <JsonWireStruct T>
struct StructDecodeTable {
  static constexpr std::size_t kCount =
      std::tuple_size_v<decltype(GetFieldTable<T>())>;
  static constexpr auto kFields =
      []<std::size_t... Is>(std::index_sequence<Is...>) consteval {
        return std::array<CompactDecodeField, kCount>{
            MakeCompactDecodeField<T, Is>()...};
      }(std::make_index_sequence<kCount>{});
};

template <JsonWireStruct T>
Status DecodeStruct(View view, T& out, const DecodePolicy& policy,
                    const PathNode* path, bool is_root) {
  static_assert(IsValidWireStruct<T>(),
                "Wire Struct field descriptor table has empty or duplicate "
                "keys or invalid constraints");
  if constexpr (StructDecodeTable<T>::kCount == 0) {
    return DecodeStructByTable(view, &out, {}, nullptr, policy, path, is_root);
  } else {
    return DecodeStructByTable(view, &out, StructDecodeTable<T>::kFields,
                               StructOffsets<T>(), policy, path, is_root);
  }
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
  constexpr std::size_t kCount =
      std::tuple_size_v<decltype(GetFieldTable<T>())>;
  std::vector<std::string_view> required;
  [&]<std::size_t... Is>(std::index_sequence<Is...>) {
    (([&] {
       constexpr auto kField = std::get<Is>(GetFieldTable<T>());
       if (is_root && options.include_root_field != nullptr &&
           !options.include_root_field(kField.key)) {
         return;
       }
       writer.BeginObject(kField.key);
       WriteValueSchema<UnwrapOptional<typename decltype(kField)::MemberType>>(
           writer, kField.options);
       writer.EndObject();
       if constexpr (kField.options.required) {
         required.push_back(kField.key);
       }
     }()),
     ...);
  }(std::make_index_sequence<kCount>{});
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
