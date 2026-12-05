# RPC session context

`get_messages` returns the active branch's effective context. By default, when
that branch contains a Compaction Boundary, the response contains only the
latest boundary's optional system checkpoint and `compactionSummary`, the
boundary's retained non-genesis suffix, and entries appended after it. Older
compacted entries and older summaries are not sent again. `get_state.messageCount` counts this same default view.

Pass `{"type":"get_messages","include_compacted":true}` to retrieve every
message-bearing entry in the full active lineage, including all compaction
summaries. The field defaults to `false`.

Pi `custom_message` entries are preserved and returned with role `custom`;
they also enter subsequent model context as user messages. Persisted entries
whose types Pike cannot model are still omitted with parent remapping, but
`get_state.unsupported_record_count` reports how many were omitted.
