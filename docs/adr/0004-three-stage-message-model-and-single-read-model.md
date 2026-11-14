# Three-Stage Message Model and Single ReadModel Projection

Status: accepted

Pike separates session domain records (`ConversationRecord`), context window compilation (`ContextCompiler`), and provider-facing model inputs (`InferenceRequest`) so product session semantics never leak into `pike_ai`. Frontends (`pike_frontend_cli` and `pike_frontend_tui`) interact with `pike_session` exclusively by submitting `SessionCommand` values and observing a single self-sufficient `ReadModel` stream (`Base` + `Patch`) that includes in-flight tool execution state, guaranteeing that any late-joining or recovering observer converges to the exact live state.
