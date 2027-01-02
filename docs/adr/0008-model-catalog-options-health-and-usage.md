# ADR-0008: Model Discovery and the Limits of Provider Reports

- Status: accepted

The Model Catalog gives operators a usable view even when a provider is unreachable. CLI and Resident Daemon probes use declarations and cached results to avoid spending network time and provider quota on routine status checks. An explicit refresh requests live discovery. A ready route with neither cached nor declared models can also trigger a bounded discovery request unless offline. Global probes ignore the workspace. Workspace probes respect Project Trust without prompting or granting it.

A provider can be ready locally and still refuse a request. Catalog entries carry Metadata Provenance because a declared limit, a discovered value and a family estimate warrant different confidence. An unknown capability leaves support unresolved. Credential selection follows [ADR-0015](0015-provider-credential-order.md).

Gateway errors can echo credentials and prompts. AI classifies failures before publishing them to discovery, inference and summary callers. Only recognized codes, validated status and retry facts, and Pike's own description of the failed step and category are diagnostic inputs. See [AI Q122](https://github.com/lanshengzhi/pike/issues/225#issuecomment-8209233929) and [L6 Q48–Q51](https://github.com/lanshengzhi/pike/issues/229#issuecomment-8253595416).

## Model identity and delivery

Different providers can offer the same model ID with different capabilities and prices. Pike qualifies catalog identities by provider, even though the CLI accepts shorthand and partial matches. The selected route and model describe what Pike requests. A model name reported in a response is separate evidence. Neither establishes which upstream deployment handled the request.

A timeout or disconnect can leave delivery and charges uncertain. A retry can incur additional usage. Session Affinity, a stable Prompt Prefix and cache policy can encourage reuse, but only the provider can report a cache hit. A requested retention period cannot establish when an upstream cache entry expires.

## Context and usage

Context Occupancy uses the latest assistant response with usable token counts, excluding failed and aborted responses. Summing successive calls would count shared context repeatedly and overstate how close the model is to its limit. Context Compaction invalidates the earlier occupancy measurement on the active branch.

Prompt Run totals instead accumulate recorded usage under the same Turn ID, including summary work attributed to that run. Missing reports can leave gaps. A provider-reported zero cost is meaningful, a catalog estimate depends on the available prices, and an unknown cost gives no evidence that the work was free. These observations cannot establish an invoice or a subscription balance.
