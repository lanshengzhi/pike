# ADR-0009: Attachment Integrity and Media Storage

- Status: accepted

A local path can change between submission and replay. Pike reads image and PDF inputs at submission, checks their signatures and size limits, and stores accepted media before recording references. With a data directory, sessions share a private, content-addressed Media Blob Store. Without a durable store, media stays in memory.

[L6 Q119](https://github.com/lanshengzhi/pike/issues/229#issuecomment-8254222313) moves attachment preparation to workers. The Session admits submissions in order after preparation. A slow file can delay the submission reply while the Host answers queries and handles interrupts. An interrupt cancels submissions still awaiting admission. A late read cannot start a Prompt Run or publish a prompt. Workers can finish a content-addressed blob write after cancellation.

Keeping bytes out of prompt history and Read Model updates avoids copying large encoded payloads whenever a client attaches or forks a session. A JSONL export therefore depends on separately available blobs. Pike also collapses identical inputs within a submission by digest, so even differently named copies can yield a single attachment.

Under [L6 Q101](https://github.com/lanshengzhi/pike/issues/229#issuecomment-8254041895), Pike compares the stored bytes with the validated input before reusing a blob and after publishing a new or repaired copy. Each retrieval checks the SHA-256 of the bytes read against the Media Reference, even when the Session already has a Base64 encoding. This adds a bounded read and a hash per retrieved blob. The Context Compiler can share the verified result across references in one request.

## What reaches the model

Pike can send a PDF directly without asking a tool to extract its contents. If a model is known to lack a required modality, Pike rejects a media-only session prompt. With accompanying text, Pike keeps a textual reference and warns about the omitted media. Unknown support leaves the decision open to the provider.

The Context Compiler loads bytes for the Active Window as needed. It can substitute text when a blob is missing or fails verification, the current model or protocol cannot accept it, or the request would exceed its media budget. A PDF with an unknown page count cannot safely fit a bounded page budget. These substitutions keep history usable after a model switch without rewriting what the operator submitted. Tool access to a referenced path remains subject to [ADR-0004](0004-execution-policy-and-tool-approval-gate.md).

## Generate

Ordinary [Generate calls](../usage.md) use the Model Runtime directly so a utility request needs no session history or workspace tools. The Resident Daemon can reuse its connections for these calls. The caller deadline includes loading and validating attachments, including those for `investigate`.

At the output limit, unstructured Generate returns `outcome` set to `truncated` with partial text and any reported usage. An investigation ends immediately and skips schema synthesis. HTTP 413 alone ends the request with an error, preserving the caller's choice of attachments and schema. [L6 Q103–104](https://github.com/lanshengzhi/pike/issues/229#issuecomment-8254041895)

To accommodate provider differences, Pike can currently retry an upstream HTTP 400 bad request without inline media when text is available, or replace native schema parameters with instructions in the prompt. Both fallbacks can occur in one call. Warnings on success tell the caller how the request changed.

The output envelope and the structured result contract are separate: `--json` only wraps the result in a JSON object and never forces model text to be JSON. A requested `output_schema` is forwarded natively with `strict` expressing the requested wire constraint, and requires normal completion plus exactly one complete JSON value of any JSON type surrounded only by JSON whitespace. Fences, surrounding prose, multiple values, non-JSON whitespace, malformed or truncated JSON, and abnormal completion (length truncation even with parseable text, refusal or content filtering, tool-only replies, empty text, or missing termination) fail instead of reporting success. Pike does not extract, repair, choose among values or start a repair inference for such a reply — though an upstream HTTP 400 fallback reply, while that fallback still exists, must satisfy the same condition.

Pike checks syntax and completion, never full schema conformance. Returning parseable values without claiming schema conformance avoids two failure modes of the earlier extractor and prompt-schema fallback: silently stripping prose or fences hid that the model or route had ignored the native wire constraint, and treating any embedded object as success conflated JSON syntax with the caller's schema. A caller's schema can require fields or types that `{}` or `null` violates; only the caller knows that schema and owns validating `json` against it. (Decisions: [L1 §3](https://github.com/lanshengzhi/pike/issues/223#issuecomment-8189679753) and [final reconciliation Q57](https://github.com/lanshengzhi/pike/issues/230#issuecomment-8256585157). Removal of the upstream HTTP 400 fallback requests and of `investigate` remain separate steps.)

The optional `investigate` mode needs workspace evidence. It uses a bounded, in-memory session with read-only file tools, MCP disabled and no interactive approvals. It can make several model calls, including a separate request to synthesize structured output.
