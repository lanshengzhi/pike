#include "pike/ai/ModelRuntime.hpp"

#include "pike/ai/OpenAiCompatAdapter.hpp"

#include <utility>

namespace pike::ai {

struct ModelRuntime::Impl {
  explicit Impl(OpenAiCompatAdapter connection)
      : gateway(std::move(connection)) {}
  OpenAiCompatAdapter gateway;
  std::vector<ModelInfo> models;
  std::string active_model;

  const ModelInfo* Find(std::string_view id) const {
    for (const auto& model : models)
      if (model.id == id) return &model;
    return nullptr;
  }
};

Result<ModelRuntime> ModelRuntime::Create(EventLoop& loop,
                                          HttpTransport& transport,
                                          const Catalog& catalog) {
  if (catalog.models.empty())
    return Fail(ErrorCode::kInvalidArgument, "magpie catalog is empty");
  const auto& first = catalog.models.front();
  if (catalog.base_url.empty())
    return Fail(ErrorCode::kInvalidArgument, "magpie gateway URL is empty");
  auto gateway = OpenAiCompatAdapter::Create(
      loop, transport,
      {.base_url = catalog.base_url, .api_key = catalog.api_key});
  if (!gateway) return std::unexpected(gateway.error());
  ModelRuntime runtime;
  runtime.impl_ = std::make_unique<Impl>(std::move(*gateway));
  for (const auto& model : catalog.models) {
    if (model.id.empty())
      return Fail(ErrorCode::kInvalidArgument, "magpie model id is empty");
    if (runtime.impl_->Find(model.id))
      return Fail(ErrorCode::kAlreadyExists,
                  "duplicate magpie model id '" + model.id + "'");
    runtime.impl_->models.push_back(model);
  }
  runtime.impl_->active_model =
      catalog.default_model.empty() ? first.id : catalog.default_model;
  PIKE_TRY(runtime.ValidateModel(runtime.impl_->active_model));
  return runtime;
}

ModelRuntime::~ModelRuntime() = default;
ModelRuntime::ModelRuntime(ModelRuntime&&) noexcept = default;
ModelRuntime& ModelRuntime::operator=(ModelRuntime&&) noexcept = default;

Result<void> ModelRuntime::Stream(const InferenceRequest& request,
                                  EventCallback on_event) {
  const std::string_view id = request.model.empty()
                                  ? std::string_view{impl_->active_model}
                                  : request.model;
  const ModelInfo* model = impl_->Find(id);
  if (!model)
    return Fail(ErrorCode::kNotFound,
                "unknown model id '" + std::string{id} + "'");
  const ThinkingLevel level =
      ClampThinkingLevel(request.thinking, model->thinking.max_level);
  InferenceRequest effective = request;
  effective.model = model->id;
  effective.thinking = level;
  return impl_->gateway.Stream(effective, std::move(on_event));
}
bool ModelRuntime::CancelActive() { return impl_->gateway.CancelActive(); }
void ModelRuntime::SetSessionAffinity(std::string_view id) {
  impl_->gateway.SetSessionAffinity(id);
}
Result<void> ModelRuntime::ValidateModel(std::string_view model) const {
  if (model.empty())
    return Fail(ErrorCode::kInvalidArgument, "model id must not be empty");
  if (!impl_->Find(model))
    return Fail(ErrorCode::kNotFound,
                "unknown model id '" + std::string{model} + "'");
  return Ok();
}
Result<void> ModelRuntime::SelectModel(std::string_view model) {
  PIKE_TRY(ValidateModel(model));
  impl_->active_model = model;
  return Ok();
}
std::optional<ModelInfo> ModelRuntime::ResolveModel(
    std::string_view model) const {
  const auto* info = impl_->Find(
      model.empty() ? std::string_view{impl_->active_model} : model);
  return info ? std::optional<ModelInfo>{*info} : std::nullopt;
}
const std::vector<ModelInfo>& ModelRuntime::Models() const noexcept {
  return impl_->models;
}
std::string_view ModelRuntime::ActiveModel() const noexcept {
  return impl_->active_model;
}

}  // namespace pike::ai
