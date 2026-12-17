# Enrichment coverage

`GET /api/v1/documents/tasks/{task_id}/progress` includes `enrichment_coverage`. For a completed task with a document id and enrichment rows, it reports the document's current `enrich_state` counts:

```json
{"total": 8, "ok": 5, "pending_retry": 2, "failed_permanent": 1}
```

These are the same buckets as `counts` in the `POST /api/v1/namespaces/{ns}/enrich/backfill` response. Counts are read on each request, so later backfill repairs appear when the task is polled again. Task completion does not mean that enrichment succeeded for every chunk.

The field is `null` when the task is not completed, has no document id, the document has no enrichment rows (for example, no enrichment LLM is configured), the namespace is not loaded, the store cannot be opened, the read fails, or an internal error occurs. The last four cases produce server warnings; the first three are normal and do not log warnings.

The gauges `cortrix_enricher_pending_chunks` and `cortrix_enricher_failed_chunks` sum `pending_retry` and `failed_permanent` rows, respectively, over namespaces open in the pool. They refresh once when the retry sweeper starts, without enqueueing work, then at each periodic sweep. `spc.enrich_sweep_interval_sec` sets the interval; the default is 60 seconds. A namespace whose count fails is left out of that refresh, but its due rows are still considered for retries. A sweep targeting just one namespace does not update these pool-wide gauges.

Rows belonging to deleted documents are still counted, a known limitation tracked in [#377](https://github.com/cortrix/cortrix/issues/377). When no enrichment LLM is configured, the sweeper does not run and the gauges stay at zero.
