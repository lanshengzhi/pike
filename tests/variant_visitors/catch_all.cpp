std::visit([](const auto& v) {
  using T = std::decay_t<decltype(v)>;
  if constexpr (true || std::is_same_v<T, A>) {}
  else { static_assert(kAlwaysFalse<T>); }
}, value);
