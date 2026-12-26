# Namespace limit

An instance holds at most `namespace.max_namespaces_per_instance` namespaces. Every namespace stays loaded for the life of the process, so the limit bounds the memory, open files, and startup work the instance takes on.

| Setting | Value |
| --- | --- |
| Configuration key | `namespace.max_namespaces_per_instance` |
| Environment variable | `CORTRIX_NAMESPACE_MAX_NAMESPACES_PER_INSTANCE` |
| Default | 64 |
| Allowed range | 1 to 1024 |

The value is global to the instance and is read at startup; a change needs a restart. The environment variable overrides the configuration file. An empty variable counts as not set. A value that is not an integer, or is outside 1 to 1024, stops the server from starting, exactly like the same mistake in the file. Docker Compose forwards only the variables listed in `deploy/docker-compose.yml`; `CORTRIX_NAMESPACE_MAX_NAMESPACES_PER_INSTANCE` is on that list, so you can set it in the shell or in `deploy/.env`.

```yaml
namespace:
  max_namespaces_per_instance: 128
```

## What each namespace costs

Instances with up to 384 namespaces have been tested. Figures for 385 to 1024 are extrapolated in a straight line and have not been tested.

- Memory: about 45 MiB resident per namespace, on top of about 1.9 GiB for the process and models.
- Open files: 11 file descriptors for a namespace that has ingested documents since the server started, 6 for one that has not. Queries and memory reads and writes do not change this. Requests in flight and the workers that run cross-namespace queries use more, but that does not grow with the number of namespaces; the fixed 256 in the formula below covers it.

At startup the server estimates `1.9 GiB + 45 MiB x limit` and logs a warning when that is more than the memory it can see (the container memory limit when there is one, otherwise physical memory). The warning names a suggested limit and does not stop startup. These suggestions are estimates for mostly empty namespaces with room left for data and queries, not measurements:

| Memory | Suggested limit |
| --- | --- |
| 4 GB | 20 |
| 8 GB | 64 |
| 16 GB | 128 |
| 32 GB | 256 |

The default of 64 therefore exceeds what a 4 GB machine can hold when all 64 namespaces exist. It only becomes a problem as namespaces are created; set a lower limit if the machine is small.

## Open-file limit

The server needs `11 x limit + 256` file descriptors. At startup it raises its soft limit (`RLIMIT_NOFILE`) to the hard limit; if the hard limit is unlimited or the raise fails, it raises to the number it needs. Most environments need no change. The default of 64 needs 960, which fits the common soft and hard limit of 1024.

If the limit is still too low, the server refuses to start and the error names three numbers: the current limit, the number needed, and the largest number of namespaces the current limit allows. To raise the limit:

| Limit | File descriptors needed |
| --- | --- |
| 64 | 960 |
| 128 | 1,664 |
| 256 | 3,072 |
| 384 | 4,480 |
| 1024 | 11,520 |

With Docker Compose, add a `ulimits` entry to the service, for example `nofile: { soft: 16384, hard: 16384 }`. With a shell, run `ulimit -n 16384` before starting the server. On macOS the default soft limit is 256; the server raises it by itself, up to the hard limit.

## Where the errors appear

Startup checks (the limit's range, the open-file limit, and the catalog check below) run before any model is loaded. In a container, a refused start ends only the server process, and the container supervisor starts it again, so the instance looks like it never becomes ready. Read the container log (`docker compose logs cortrix`) for the line that starts with `Refusing to start` or `[config] ERROR`.

## Lowering the limit

If the catalog already holds more namespaces than the new limit allows, the server refuses to start. The error gives both numbers. Raise the limit to at least the number in the catalog, start the server, delete the namespaces you no longer need, then lower the limit again and restart. A namespace that fails to load still counts toward the limit, and a single failed load never stops the server from starting.

Creating a namespace on a full instance returns HTTP 429 `CX_ERR_NS_QUOTA_EXCEEDED` with `current_count`, `limit`, and `namespace_id` in `structured_data`. The count is the number of namespaces that are not deleted. The check runs together with the insert, so two requests racing for the last slot cannot both succeed. A refused create leaves no namespace behind.

### Upgrading from an earlier version

Earlier versions left an empty namespace in the list for every create that was refused because the limit was reached. These namespaces count toward the limit. An instance that filled up to 64 and then refused one more create holds 65 namespaces, and the new version refuses to start with the default limit. Raise `namespace.max_namespaces_per_instance` to the number in the error, start the server, and delete the empty namespaces (they load as empty namespaces).

## Removed settings

`namespace.max_active` and `namespace.idle_timeout_s` have been removed. They were read and validated but nothing used them. If either is still in your configuration file the server logs a warning that the key has no effect and starts normally. Remove the key. It is not a name for the limit above.

## Queries across namespaces

A single query can span at most `scatter.max_namespaces_per_query` namespaces (default 100, range 1 to 1000). When a caller can reach more namespaces than that, a `["*"]` query over all of them is rejected with 400 `CX_ERR_TOO_MANY_NAMESPACES`. If you set the namespace limit above 100, raise `scatter.max_namespaces_per_query` along with it.
