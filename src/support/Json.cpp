#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"

#include <yyjson.h>

#include <algorithm>
#include <cmath>
#include <concepts>
#include <cstdlib>
#include <limits>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::json {
namespace {

using UniqueCharBuf = std::unique_ptr<char, decltype(&std::free)>;

struct MutDocDeleter {
  void operator()(yyjson_mut_doc* d) const noexcept {
    if (d != nullptr) {
      yyjson_mut_doc_free(d);
    }
  }
};

using UniqueMutDoc = std::unique_ptr<yyjson_mut_doc, MutDocDeleter>;

yyjson_val* AsVal(void* raw) noexcept { return static_cast<yyjson_val*>(raw); }

Value ConvertVal(yyjson_val* val) {
  if (val == nullptr) {
    return Value{Null{}};
  }
  switch (yyjson_get_type(val)) {
    case YYJSON_TYPE_NULL:
      return Value{Null{}};
    case YYJSON_TYPE_BOOL:
      return Value{yyjson_get_bool(val)};
    case YYJSON_TYPE_NUM: {
      const auto sub = yyjson_get_subtype(val);
      if (sub == YYJSON_SUBTYPE_UINT) {
        return Value{static_cast<std::uint64_t>(yyjson_get_uint(val))};
      }
      if (sub == YYJSON_SUBTYPE_SINT) {
        return Value{static_cast<std::int64_t>(yyjson_get_sint(val))};
      }
      return Value{yyjson_get_real(val)};
    }
    case YYJSON_TYPE_STR:
      return Value{std::string{yyjson_get_str(val), yyjson_get_len(val)}};
    case YYJSON_TYPE_ARR: {
      Array arr;
      arr.reserve(yyjson_arr_size(val));
      yyjson_arr_iter it = yyjson_arr_iter_with(val);
      while (yyjson_val* elem = yyjson_arr_iter_next(&it)) {
        arr.push_back(ConvertVal(elem));
      }
      return Value{std::move(arr)};
    }
    case YYJSON_TYPE_OBJ: {
      Object obj;
      yyjson_obj_iter it = yyjson_obj_iter_with(val);
      while (yyjson_val* key = yyjson_obj_iter_next(&it)) {
        yyjson_val* child = yyjson_obj_iter_get_val(key);
        obj.insert_or_assign(
            std::string{yyjson_get_str(key), yyjson_get_len(key)},
            ConvertVal(child));
      }
      return Value{std::move(obj)};
    }
    default:
      return Value{Null{}};
  }
}

std::string TakeJsonString(char* raw, std::size_t len) {
  UniqueCharBuf buf(raw, &std::free);
  return buf ? std::string{buf.get(), len} : std::string{};
}

yyjson_mut_val* MakeMutVal(yyjson_mut_doc* doc, Null) noexcept {
  return yyjson_mut_null(doc);
}

yyjson_mut_val* MakeMutVal(yyjson_mut_doc* doc, bool v) noexcept {
  return yyjson_mut_bool(doc, v);
}

yyjson_mut_val* MakeMutVal(yyjson_mut_doc* doc, std::int64_t v) noexcept {
  return yyjson_mut_sint(doc, v);
}

yyjson_mut_val* MakeMutVal(yyjson_mut_doc* doc, std::uint64_t v) noexcept {
  return yyjson_mut_uint(doc, v);
}

yyjson_mut_val* MakeMutVal(yyjson_mut_doc* doc, double v) noexcept {
  return std::isfinite(v) ? yyjson_mut_real(doc, v) : yyjson_mut_null(doc);
}

yyjson_mut_val* MakeMutVal(yyjson_mut_doc* doc, std::string_view s) noexcept {
  return yyjson_mut_strncpy(doc, s.data(), s.size());
}

yyjson_mut_val* MakeMutVal(yyjson_mut_doc* doc, const std::string& s) noexcept {
  return MakeMutVal(doc, std::string_view{s});
}

yyjson_mut_val* MakeMutRaw(yyjson_mut_doc* doc,
                           std::string_view raw_json) noexcept {
  return raw_json.empty()
             ? yyjson_mut_null(doc)
             : yyjson_mut_rawncpy(doc, raw_json.data(), raw_json.size());
}

yyjson_mut_val* MakeMutVal(yyjson_mut_doc* doc, const RawJson& raw) noexcept {
  return MakeMutRaw(doc, raw.str);
}

yyjson_mut_val* MakeMutVal(yyjson_mut_doc* doc, const Value& value) noexcept {
  return std::visit(
      [doc](const auto& v) -> yyjson_mut_val* {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::same_as<T, Array>) {
          yyjson_mut_val* out = yyjson_mut_arr(doc);
          for (const Value& elem : v) {
            yyjson_mut_arr_append(out, MakeMutVal(doc, elem));
          }
          return out;
        } else if constexpr (std::same_as<T, Object>) {
          yyjson_mut_val* out = yyjson_mut_obj(doc);
          for (const auto& [k, val] : v) {
            yyjson_mut_obj_add(out, MakeMutVal(doc, k), MakeMutVal(doc, val));
          }
          return out;
        } else {
          return MakeMutVal(doc, v);
        }
      },
      value.Raw());
}

std::string WriteMutDoc(yyjson_mut_doc* doc, yyjson_write_flag flags) {
  if (doc == nullptr || yyjson_mut_doc_get_root(doc) == nullptr) {
    return {};
  }
  std::size_t len = 0;
  yyjson_write_err err{};
  char* raw = yyjson_mut_write_opts(doc, flags, nullptr, &len, &err);
  return TakeJsonString(raw, len);
}

template <typename T>
std::string WriteSingle(const T& root, yyjson_write_flag flags) {
  UniqueMutDoc doc(yyjson_mut_doc_new(nullptr));
  yyjson_mut_doc_set_root(doc.get(), MakeMutVal(doc.get(), root));
  return WriteMutDoc(doc.get(), flags);
}

}  // namespace

// ---- Value ----

Value Value::MakeObject(
    std::initializer_list<std::pair<std::string_view, Value>> fields) {
  Object obj;
  for (const auto& [k, v] : fields) {
    obj.insert_or_assign(std::string{k}, v);
  }
  return Value{std::move(obj)};
}

Value Value::MakeArray(std::initializer_list<Value> items) {
  Array arr;
  arr.reserve(items.size());
  for (const auto& item : items) {
    arr.push_back(item);
  }
  return Value{std::move(arr)};
}

std::optional<bool> Value::AsBool() const noexcept {
  if (const auto* p = std::get_if<bool>(&data_)) {
    return *p;
  }
  return std::nullopt;
}

std::optional<std::int64_t> Value::AsInt64() const noexcept {
  if (const auto* p = std::get_if<std::int64_t>(&data_)) {
    return *p;
  }
  if (const auto* p = std::get_if<std::uint64_t>(&data_)) {
    if (*p <=
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      return static_cast<std::int64_t>(*p);
    }
  }
  return std::nullopt;
}

std::optional<std::uint64_t> Value::AsUint64() const noexcept {
  if (const auto* p = std::get_if<std::uint64_t>(&data_)) {
    return *p;
  }
  if (const auto* p = std::get_if<std::int64_t>(&data_)) {
    if (*p >= 0) {
      return static_cast<std::uint64_t>(*p);
    }
  }
  return std::nullopt;
}

std::optional<double> Value::AsDouble() const noexcept {
  if (const auto* p = std::get_if<double>(&data_)) {
    return *p;
  }
  if (const auto* p = std::get_if<std::int64_t>(&data_)) {
    return static_cast<double>(*p);
  }
  if (const auto* p = std::get_if<std::uint64_t>(&data_)) {
    return static_cast<double>(*p);
  }
  return std::nullopt;
}

const std::string* Value::AsString() const noexcept {
  return std::get_if<std::string>(&data_);
}

const RawJson* Value::AsRaw() const noexcept {
  return std::get_if<RawJson>(&data_);
}

const Array* Value::AsArray() const noexcept {
  return std::get_if<Array>(&data_);
}

Array* Value::AsArray() noexcept { return std::get_if<Array>(&data_); }

const Object* Value::AsObject() const noexcept {
  return std::get_if<Object>(&data_);
}

Object* Value::AsObject() noexcept { return std::get_if<Object>(&data_); }

const Value* Value::Find(std::string_view key) const noexcept {
  const auto* obj = AsObject();
  if (obj == nullptr) {
    return nullptr;
  }
  const auto it = obj->find(key);
  return it != obj->end() ? &it->second : nullptr;
}

std::optional<std::string_view> Value::GetString(
    std::string_view key) const noexcept {
  const Value* v = Find(key);
  if (v == nullptr) {
    return std::nullopt;
  }
  if (const auto* s = v->AsString()) {
    return std::string_view{*s};
  }
  return std::nullopt;
}

std::optional<bool> Value::GetBool(std::string_view key) const noexcept {
  const Value* v = Find(key);
  return v != nullptr ? v->AsBool() : std::nullopt;
}

std::optional<std::int64_t> Value::GetInt64(
    std::string_view key) const noexcept {
  const Value* v = Find(key);
  return v != nullptr ? v->AsInt64() : std::nullopt;
}

std::optional<std::uint64_t> Value::GetUint64(
    std::string_view key) const noexcept {
  const Value* v = Find(key);
  return v != nullptr ? v->AsUint64() : std::nullopt;
}

std::optional<double> Value::GetDouble(std::string_view key) const noexcept {
  const Value* v = Find(key);
  return v != nullptr ? v->AsDouble() : std::nullopt;
}

const Array* Value::GetArray(std::string_view key) const noexcept {
  const Value* v = Find(key);
  return v != nullptr ? v->AsArray() : nullptr;
}

const Object* Value::GetObject(std::string_view key) const noexcept {
  const Value* v = Find(key);
  return v != nullptr ? v->AsObject() : nullptr;
}

// ---- ArrayCursor / ObjectCursor ----

bool ArrayCursor::Next() noexcept {
  if (index_ >= count_ || next_ptr_ == nullptr) {
    current_ptr_ = nullptr;
    return false;
  }
  yyjson_val* cur = AsVal(next_ptr_);
  current_ptr_ = cur;
  ++index_;
  next_ptr_ = (index_ < count_) ? unsafe_yyjson_get_next(cur) : nullptr;
  return true;
}

View ArrayCursor::Value() const noexcept { return View{current_ptr_}; }

bool ObjectCursor::Next() noexcept {
  if (index_ >= count_ || next_ptr_ == nullptr) {
    key_ptr_ = nullptr;
    val_ptr_ = nullptr;
    return false;
  }
  yyjson_val* key = AsVal(next_ptr_);
  yyjson_val* val = key + 1;
  key_ptr_ = key;
  val_ptr_ = val;
  ++index_;
  next_ptr_ = (index_ < count_) ? unsafe_yyjson_get_next(val) : nullptr;
  return true;
}

std::string_view ObjectCursor::Key() const noexcept {
  if (key_ptr_ == nullptr) {
    return {};
  }
  yyjson_val* k = AsVal(key_ptr_);
  return std::string_view{yyjson_get_str(k), yyjson_get_len(k)};
}

View ObjectCursor::Value() const noexcept { return View{val_ptr_}; }

// ---- View ----

bool View::IsNull() const noexcept {
  return raw_ != nullptr && yyjson_is_null(AsVal(raw_));
}

bool View::IsBool() const noexcept {
  return raw_ != nullptr && yyjson_is_bool(AsVal(raw_));
}

bool View::IsInt() const noexcept {
  return raw_ != nullptr && yyjson_is_sint(AsVal(raw_));
}

bool View::IsUint() const noexcept {
  return raw_ != nullptr && yyjson_is_uint(AsVal(raw_));
}

bool View::IsNumber() const noexcept {
  return raw_ != nullptr && yyjson_is_num(AsVal(raw_));
}

bool View::IsString() const noexcept {
  return raw_ != nullptr && yyjson_is_str(AsVal(raw_));
}

bool View::IsArray() const noexcept {
  return raw_ != nullptr && yyjson_is_arr(AsVal(raw_));
}

bool View::IsObject() const noexcept {
  return raw_ != nullptr && yyjson_is_obj(AsVal(raw_));
}

std::optional<bool> View::AsBool() const noexcept {
  if (!IsBool()) {
    return std::nullopt;
  }
  return yyjson_get_bool(AsVal(raw_));
}

std::optional<std::int64_t> View::AsInt64() const noexcept {
  if (raw_ == nullptr) {
    return std::nullopt;
  }
  yyjson_val* v = AsVal(raw_);
  if (yyjson_is_sint(v)) {
    return static_cast<std::int64_t>(yyjson_get_sint(v));
  }
  if (yyjson_is_uint(v)) {
    const auto u = static_cast<std::uint64_t>(yyjson_get_uint(v));
    if (u <=
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      return static_cast<std::int64_t>(u);
    }
  }
  return std::nullopt;
}

std::optional<std::uint64_t> View::AsUint64() const noexcept {
  if (raw_ == nullptr) {
    return std::nullopt;
  }
  yyjson_val* v = AsVal(raw_);
  if (yyjson_is_uint(v)) {
    return static_cast<std::uint64_t>(yyjson_get_uint(v));
  }
  if (yyjson_is_sint(v)) {
    const auto s = static_cast<std::int64_t>(yyjson_get_sint(v));
    if (s >= 0) {
      return static_cast<std::uint64_t>(s);
    }
  }
  return std::nullopt;
}

std::optional<double> View::AsDouble() const noexcept {
  if (!IsNumber()) {
    return std::nullopt;
  }
  return yyjson_get_num(AsVal(raw_));
}

std::optional<std::string_view> View::AsString() const noexcept {
  if (!IsString()) {
    return std::nullopt;
  }
  yyjson_val* v = AsVal(raw_);
  return std::string_view{yyjson_get_str(v), yyjson_get_len(v)};
}

std::string View::AsRawJson() const {
  if (raw_ == nullptr) {
    return {};
  }
  std::size_t len = 0;
  yyjson_write_err err{};
  char* raw = yyjson_val_write_opts(AsVal(raw_), YYJSON_WRITE_NOFLAG, nullptr,
                                    &len, &err);
  return TakeJsonString(raw, len);
}

std::size_t View::Size() const noexcept {
  if (raw_ == nullptr) {
    return 0;
  }
  yyjson_val* v = AsVal(raw_);
  if (yyjson_is_arr(v)) {
    return yyjson_arr_size(v);
  }
  if (yyjson_is_obj(v)) {
    return yyjson_obj_size(v);
  }
  return 0;
}

View View::At(std::size_t index) const noexcept {
  if (!IsArray()) {
    return {};
  }
  return View{yyjson_arr_get(AsVal(raw_), index)};
}

View View::Find(std::string_view key) const noexcept {
  if (!IsObject()) {
    return {};
  }
  return View{yyjson_obj_getn(AsVal(raw_), key.data(), key.size())};
}

std::optional<std::string_view> View::GetString(
    std::string_view key) const noexcept {
  return Find(key).AsString();
}

std::optional<bool> View::GetBool(std::string_view key) const noexcept {
  return Find(key).AsBool();
}

std::optional<std::int64_t> View::GetInt64(
    std::string_view key) const noexcept {
  return Find(key).AsInt64();
}

std::optional<std::uint64_t> View::GetUint64(
    std::string_view key) const noexcept {
  return Find(key).AsUint64();
}

std::optional<double> View::GetDouble(std::string_view key) const noexcept {
  return Find(key).AsDouble();
}

ArrayCursor View::ArrayIter() const noexcept {
  ArrayCursor cur;
  if (!IsArray()) {
    return cur;
  }
  yyjson_val* arr = AsVal(raw_);
  cur.count_ = yyjson_arr_size(arr);
  cur.next_ptr_ = cur.count_ > 0 ? yyjson_arr_get_first(arr) : nullptr;
  return cur;
}

ObjectCursor View::ObjectIter() const noexcept {
  ObjectCursor cur;
  if (!IsObject()) {
    return cur;
  }
  yyjson_val* obj = AsVal(raw_);
  cur.count_ = yyjson_obj_size(obj);
  cur.next_ptr_ = cur.count_ > 0 ? unsafe_yyjson_get_first(obj) : nullptr;
  return cur;
}

Status View::RejectUnknownKeys(
    std::span<const std::string_view> allowed) const {
  if (!IsObject()) {
    return Fail(ErrorCode::kInvalidArgument, "expected JSON object");
  }
  for (auto it = ObjectIter(); it.Next();) {
    const std::string_view key = it.Key();
    if (std::ranges::find(allowed, key) == allowed.end()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "unknown JSON key '" + std::string{key} + "'");
    }
  }
  return Ok();
}

Value View::ToValue() const { return ConvertVal(AsVal(raw_)); }

// ---- Doc ----

Doc::~Doc() noexcept { Reset(); }

Doc::Doc(Doc&& other) noexcept : doc_(std::exchange(other.doc_, nullptr)) {}

Doc& Doc::operator=(Doc&& other) noexcept {
  if (this != &other) {
    Reset();
    doc_ = std::exchange(other.doc_, nullptr);
  }
  return *this;
}

void Doc::Reset() noexcept {
  if (doc_ != nullptr) {
    yyjson_doc_free(static_cast<yyjson_doc*>(doc_));
    doc_ = nullptr;
  }
}

View Doc::Root() const noexcept {
  if (doc_ == nullptr) {
    return {};
  }
  return View{yyjson_doc_get_root(static_cast<yyjson_doc*>(doc_))};
}

// ---- Writer ----

struct Writer::State {
  UniqueMutDoc doc{yyjson_mut_doc_new(nullptr)};
  std::vector<yyjson_mut_val*> stack{};
  yyjson_mut_val* pending_key{nullptr};

  void SetKey(std::string_view key) {
    if (!stack.empty()) {
      pending_key = MakeMutVal(doc.get(), key);
    }
  }

  void AttachRootOrElem(yyjson_mut_val* val) {
    if (pending_key != nullptr && !stack.empty()) {
      yyjson_mut_val* k = std::exchange(pending_key, nullptr);
      yyjson_mut_obj_add(stack.back(), k, val);
    } else if (stack.empty()) {
      yyjson_mut_doc_set_root(doc.get(), val);
    } else {
      yyjson_mut_arr_append(stack.back(), val);
    }
  }

  void AttachField(std::string_view key, yyjson_mut_val* val) {
    pending_key = nullptr;
    if (stack.empty()) {
      return;
    }
    yyjson_mut_obj_add(stack.back(), MakeMutVal(doc.get(), key), val);
  }

  void PushContainer(yyjson_mut_val* container) {
    AttachRootOrElem(container);
    stack.push_back(container);
  }

  void PushFieldContainer(std::string_view key, yyjson_mut_val* container) {
    AttachField(key, container);
    stack.push_back(container);
  }

  void PopContainer() noexcept {
    pending_key = nullptr;
    if (!stack.empty()) {
      stack.pop_back();
    }
  }

  template <typename T>
  void WriteElem(const T& v) {
    AttachRootOrElem(MakeMutVal(doc.get(), v));
  }

  template <typename T>
  void WriteField(std::string_view key, const T& v) {
    AttachField(key, MakeMutVal(doc.get(), v));
  }
};

Writer::Writer() : state_(std::make_unique<State>()) {}
Writer::~Writer() noexcept = default;
Writer::Writer(Writer&& other) noexcept = default;
Writer& Writer::operator=(Writer&& other) noexcept = default;

void Writer::BeginObject() {
  state_->PushContainer(yyjson_mut_obj(state_->doc.get()));
}
void Writer::EndObject() { state_->PopContainer(); }
void Writer::BeginArray() {
  state_->PushContainer(yyjson_mut_arr(state_->doc.get()));
}
void Writer::EndArray() { state_->PopContainer(); }
void Writer::Key(std::string_view key) { state_->SetKey(key); }

void Writer::BeginObject(std::string_view key) {
  state_->PushFieldContainer(key, yyjson_mut_obj(state_->doc.get()));
}

void Writer::BeginArray(std::string_view key) {
  state_->PushFieldContainer(key, yyjson_mut_arr(state_->doc.get()));
}

void Writer::NullElem() { state_->WriteElem(Null{}); }
void Writer::Elem(bool v) { state_->WriteElem(v); }
void Writer::Elem(std::int64_t v) { state_->WriteElem(v); }
void Writer::Elem(std::uint64_t v) { state_->WriteElem(v); }
void Writer::Elem(double v) { state_->WriteElem(v); }
void Writer::Elem(std::string_view v) { state_->WriteElem(v); }
void Writer::Elem(const RawJson& raw) { state_->WriteElem(raw); }
void Writer::Elem(const Value& v) { state_->WriteElem(v); }

void Writer::NullField(std::string_view key) {
  state_->WriteField(key, Null{});
}
void Writer::Field(std::string_view key, bool v) { state_->WriteField(key, v); }
void Writer::Field(std::string_view key, std::int64_t v) {
  state_->WriteField(key, v);
}
void Writer::Field(std::string_view key, std::uint64_t v) {
  state_->WriteField(key, v);
}
void Writer::Field(std::string_view key, double v) {
  state_->WriteField(key, v);
}
void Writer::Field(std::string_view key, std::string_view v) {
  state_->WriteField(key, v);
}
void Writer::Field(std::string_view key, const RawJson& raw) {
  RawField(key, raw.str);
}
void Writer::Field(std::string_view key, const Value& v) {
  state_->WriteField(key, v);
}

void Writer::RawField(std::string_view key, std::string_view raw_json) {
  state_->AttachField(key, MakeMutRaw(state_->doc.get(), raw_json));
}

void Writer::StrArrayField(std::string_view key,
                           const std::vector<std::string>& items) {
  BeginArray(key);
  for (const std::string& item : items) {
    Elem(std::string_view{item});
  }
  EndArray();
}

void Writer::StrMapField(std::string_view key,
                         const std::map<std::string, std::string>& entries) {
  BeginObject(key);
  for (const auto& [k, v] : entries) {
    Field(std::string_view{k}, std::string_view{v});
  }
  EndObject();
}

std::string Writer::Finish() const {
  return WriteMutDoc(state_->doc.get(), YYJSON_WRITE_NOFLAG);
}

std::string Writer::FinishPretty() const {
  return WriteMutDoc(state_->doc.get(), YYJSON_WRITE_PRETTY_TWO_SPACES);
}

// ---- Free Functions ----

Result<Doc> ParseDoc(std::string_view raw) {
  yyjson_doc* doc = yyjson_read(raw.data(), raw.size(), YYJSON_READ_NOFLAG);
  if (doc != nullptr) {
    return Doc{doc};
  }
  // Cold error path: re-parse a mutable copy with yyjson_read_opts to surface
  // yyjson's structured diagnostic message and byte offset without const_cast.
  std::string copy{raw};
  yyjson_read_err err{};
  yyjson_doc* retry = yyjson_read_opts(copy.data(), copy.size(),
                                       YYJSON_READ_NOFLAG, nullptr, &err);
  if (retry != nullptr) {
    return Doc{retry};
  }
  std::string msg = "invalid JSON";
  if (err.msg != nullptr && err.msg[0] != '\0') {
    msg += ": ";
    msg += err.msg;
  }
  msg += " at byte " + std::to_string(err.pos);
  return Fail(ErrorCode::kInvalidArgument, std::move(msg));
}

Result<Value> Parse(std::string_view raw) {
  PIKE_ASSIGN_OR_RETURN(Doc doc, ParseDoc(raw));
  return doc.Root().ToValue();
}

std::string Write(const Value& value) {
  return WriteSingle(value, YYJSON_WRITE_NOFLAG);
}

std::string WritePretty(const Value& value) {
  return WriteSingle(value, YYJSON_WRITE_PRETTY_TWO_SPACES);
}

std::string QuoteString(std::string_view text) {
  return WriteSingle(text, YYJSON_WRITE_NOFLAG);
}

namespace detail {

std::string FormatPath(const PathNode* node) {
  std::vector<const PathNode*> chain;
  for (const PathNode* cur = node; cur != nullptr; cur = cur->parent) {
    chain.push_back(cur);
  }
  std::string out;
  for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
    const PathNode* seg = *it;
    if (seg->index.has_value()) {
      out.push_back('[');
      out += std::to_string(*seg->index);
      out.push_back(']');
    } else if (!seg->key.empty()) {
      if (!out.empty()) {
        out.push_back('.');
      }
      out.append(seg->key);
    }
  }
  return out;
}

std::string FieldErrorPrefix(const PathNode* path) {
  const std::string formatted = FormatPath(path);
  if (formatted.empty()) {
    return {};
  }
  return "field '" + formatted + "': ";
}

Status FailField(const PathNode* path, std::string_view reason) {
  return Fail(ErrorCode::kInvalidArgument,
              FieldErrorPrefix(path) + std::string{reason});
}

Status FailMissingRequired(const PathNode* path) {
  return Fail(ErrorCode::kInvalidArgument,
              "missing required field '" + FormatPath(path) + "'");
}

Status PrefixFieldError(Status st, const PathNode* path) {
  if (st.has_value()) {
    return st;
  }
  const std::string prefix = FieldErrorPrefix(path);
  if (!prefix.empty()) {
    return Fail(st.error().code, prefix + st.error().message);
  }
  return st;
}

Status HandleDecodeFailure(Status st, const DecodePolicy& policy,
                           const PathNode* path, std::string_view key) {
  if (st.has_value()) {
    return Ok();
  }
  if (policy.invalid_fields == InvalidFieldPolicy::kWarnAndKeepDefault) {
    RecordWarning(policy, DecodeWarningKind::kInvalidField, path, key,
                  std::move(st.error().message));
    return Ok();
  }
  return st;
}

void RecordWarning(const DecodePolicy& policy, DecodeWarningKind kind,
                   const PathNode* path, std::string_view key,
                   std::string message) {
  if (policy.warnings != nullptr) {
    policy.warnings->push_back(DecodeWarning{
        .kind = kind,
        .path = FormatPath(path),
        .key = std::string{key},
        .message = std::move(message),
    });
  }
}

Status CheckUnknownKeys(View obj, std::span<const std::string_view> known_keys,
                        const DecodePolicy& policy, const PathNode* path,
                        bool is_root) {
  if (policy.unknown_keys == UnknownKeyPolicy::kIgnore) {
    return Ok();
  }
  for (auto it = obj.ObjectIter(); it.Next();) {
    const std::string_view key = it.Key();
    if (is_root && std::ranges::find(policy.ignored_root_keys, key) !=
                       policy.ignored_root_keys.end()) {
      continue;
    }
    const bool allowed_by_gate = !is_root ||
                                 policy.include_root_field == nullptr ||
                                 policy.include_root_field(key);
    const bool known = allowed_by_gate &&
                       std::ranges::find(known_keys, key) != known_keys.end();
    if (known) {
      continue;
    }
    const PathNode unknown_path{.parent = path, .key = key};
    const std::string full = FormatPath(&unknown_path);
    std::string msg = "unknown JSON key '" + full + "'";
    if (policy.unknown_keys == UnknownKeyPolicy::kReject) {
      return Fail(ErrorCode::kInvalidArgument, std::move(msg));
    }
    RecordWarning(policy, DecodeWarningKind::kUnknownKey, &unknown_path, key,
                  std::move(msg));
  }
  return Ok();
}

Status CheckSignedIntConstraints(std::int64_t n, const FieldOptions& opts,
                                 const PathNode* path) {
  if (opts.minimum.has_value() && n < *opts.minimum) {
    return FailField(path, "must be >= " + std::to_string(*opts.minimum));
  }
  if (opts.maximum.has_value() && n > *opts.maximum) {
    return FailField(path, "must be <= " + std::to_string(*opts.maximum));
  }
  return Ok();
}

Status CheckUnsignedIntConstraints(std::uint64_t u, const FieldOptions& opts,
                                   const PathNode* path) {
  if (opts.minimum.has_value() && *opts.minimum > 0 &&
      u < static_cast<std::uint64_t>(*opts.minimum)) {
    return FailField(path, "must be >= " + std::to_string(*opts.minimum));
  }
  if (opts.maximum.has_value() &&
      (*opts.maximum < 0 || u > static_cast<std::uint64_t>(*opts.maximum))) {
    return FailField(path, "must be <= " + std::to_string(*opts.maximum));
  }
  return Ok();
}

Status CheckFloatConstraints(double d, const FieldOptions& opts,
                             const PathNode* path) {
  if (opts.min_number.has_value() && d < *opts.min_number) {
    return FailField(path, "number below minimum");
  }
  if (opts.max_number.has_value() && d > *opts.max_number) {
    return FailField(path, "number above maximum");
  }
  return Ok();
}

Status CheckStringConstraints(const std::string& value,
                              const FieldOptions& opts, const PathNode* path) {
  if (opts.non_empty && value.empty()) {
    return FailField(path, "must be a non-empty string");
  }
  if (!opts.allowed_values.empty() &&
      std::ranges::find(opts.allowed_values, std::string_view{value}) ==
          opts.allowed_values.end()) {
    return FailField(path, "value '" + value + "' is not allowed");
  }
  return Ok();
}

Status CheckArraySizeConstraints(std::size_t count, const FieldOptions& opts,
                                 const PathNode* path) {
  if (opts.min_items.has_value() && count < *opts.min_items) {
    return FailField(path, "must contain at least " +
                               std::to_string(*opts.min_items) + " item(s)");
  }
  if (opts.max_items.has_value() && count > *opts.max_items) {
    return FailField(path, "must contain at most " +
                               std::to_string(*opts.max_items) + " item(s)");
  }
  return Ok();
}

Status DecodeBoolScalar(View view, bool& out, const PathNode* path) {
  const auto b = view.AsBool();
  if (!b.has_value()) {
    return FailField(path, "must be a boolean");
  }
  out = *b;
  return Ok();
}

Status DecodeSignedIntScalar(View view, std::int64_t& out, std::int64_t min_v,
                             std::int64_t max_v, const PathNode* path) {
  const auto n = view.AsInt64();
  if (!n.has_value()) {
    return FailField(path, "must be an integer");
  }
  if (*n < min_v || *n > max_v) {
    return FailField(path, "integer out of range");
  }
  out = *n;
  return Ok();
}

Status DecodeUnsignedIntScalar(View view, std::uint64_t& out,
                               std::uint64_t max_v, const PathNode* path) {
  const auto u = view.AsUint64();
  if (!u.has_value()) {
    return FailField(path, "must be a non-negative integer");
  }
  if (*u > max_v) {
    return FailField(path, "integer out of range");
  }
  out = *u;
  return Ok();
}

Status DecodeDoubleScalar(View view, double& out, const PathNode* path) {
  const auto d = view.AsDouble();
  if (!d.has_value() || !std::isfinite(*d)) {
    return FailField(path, "must be a finite number");
  }
  out = *d;
  return Ok();
}

Status DecodeFloatScalar(View view, float& out, const PathNode* path) {
  double d = 0.0;
  PIKE_TRY(DecodeDoubleScalar(view, d, path));
  const auto narrowed = static_cast<float>(d);
  if (!std::isfinite(narrowed)) {
    return FailField(path, "number out of range");
  }
  out = narrowed;
  return Ok();
}

Status DecodeStringScalar(View view, std::string& out, const PathNode* path) {
  const auto s = view.AsString();
  if (!s.has_value()) {
    return FailField(path, "must be a string");
  }
  out.assign(*s);
  return Ok();
}

void WriteSchemaType(Writer& writer, std::string_view type_name,
                     bool nullable) {
  if (!nullable) {
    writer.Field("type", type_name);
    return;
  }
  writer.BeginArray("type");
  writer.Elem(type_name);
  writer.Elem("null");
  writer.EndArray();
}

void WriteStringSchema(Writer& writer, const FieldOptions& opts) {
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
}

void WriteBoolSchema(Writer& writer, const FieldOptions& opts) {
  WriteSchemaType(writer, "boolean", opts.nullable);
  if (!opts.description.empty()) {
    writer.Field("description", opts.description);
  }
}

void WriteIntSchema(Writer& writer, const FieldOptions& opts) {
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
}

void WriteNumberSchema(Writer& writer, const FieldOptions& opts) {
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
}

void WriteArraySchemaHeader(Writer& writer, const FieldOptions& opts) {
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
}

void WriteMapSchemaHeader(Writer& writer, const FieldOptions& opts) {
  WriteSchemaType(writer, "object", opts.nullable);
  if (!opts.description.empty()) {
    writer.Field("description", opts.description);
  }
  writer.BeginObject("additionalProperties");
}

void WriteStructSchemaHeader(Writer& writer, bool is_root,
                             const FieldOptions& outer_opts) {
  WriteSchemaType(writer, "object", !is_root && outer_opts.nullable);
  if (!is_root && !outer_opts.description.empty()) {
    writer.Field("description", outer_opts.description);
  }
  writer.BeginObject("properties");
}

void WriteStructSchemaFooter(Writer& writer,
                             std::span<const std::string_view> required,
                             bool is_root, const SchemaOptions& options) {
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

}  // namespace detail

}  // namespace pike::json
