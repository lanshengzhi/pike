# Use magpie as the production inference gateway

Pike delegates production model discovery, provider credentials, protocol translation, and upstream routing to magpie. Pike retains the conversation, tool loop, compaction, and local recovery policy, and uses a deterministic mock for offline tests. This removes duplicate provider configuration and routing from the application at the cost of requiring a running magpie gateway for online inference.
