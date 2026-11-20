std::visit([](const auto& v) {
  using T = std::decay_t<decltype(v)>;
  if constexpr (std::is_same_v<T, A>) {}
  else { static_assert(true, "kAlwaysFalse<T>"); }
}, value);
