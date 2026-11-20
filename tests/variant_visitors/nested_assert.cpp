std::visit([](const auto& v) {
  using T = std::decay_t<decltype(v)>;
  if constexpr (std::is_same_v<T, A>) { static_assert(kAlwaysFalse<T>); }
  else { ignore(); }
}, value);
