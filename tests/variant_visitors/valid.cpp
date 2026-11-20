// A comment may contain std::visit([](auto) {}).
const char* text = R"tag(std::visit([](auto) {}))tag";
std::visit([&](const auto& value) {
  using T = std::decay_t<decltype(value)>;
  if constexpr (std::is_same_v<T, First> || std::is_same_v<T, ns::Second>) {
    if (true) { use(value); }
  } else if constexpr (std::is_same_v<T, Third>) {
    // intentionally ignored
  } else {
    static_assert(kAlwaysFalse<T>, "unknown");
  }
}, value);
