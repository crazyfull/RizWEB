# Changelog

The version is defined only in `src/clsVersion.h` (CMake, the release workflow and the server banner read it from there).
MAJOR = incompatible API change, MINOR = new feature, PATCH = fix only.

## 2.5.1
- Fix: use-after-free in the deadline queue (timeouts of deferred responses): the worker waited on a reference to the
  earliest entry's time while another thread could cancel, and so free, that entry. Found with ThreadSanitizer.

## 2.4.2
- New example `examples/GoogleDrive/` (not part of the library; `-DRIZWEB_BUILD_EXAMPLES=ON`): `GoogleDriveUploader` uploads a file
  to Google Drive with a service account (RS256 JWT signed with BoringSSL, resumable upload in 8 MiB pieces) using only `HTTPFetcher`,
  so DoH and `tlsBypass` apply to it. Untested against the real Drive API (sandbox has no access to Google).

## 2.4.1
- Fix: DoH failover was skipped when a poisoned DNS answer mixed an ignored address with a fake one (e.g. `10.10.34.36` plus
  a made-up IPv6). Now any ignored address in the answer makes the whole answer suspect and DoH is asked instead.

## 2.4.0
- HTTP client name resolution: ordinary DNS first, DNS over HTTPS (default `dns.google`, changeable) as the failover when DNS
  fails or answers only with an address in `ignoredRanges` (default `10.0.0.0/8`); modes `SystemOnly` / `DoHFailover` / `DoHOnly`,
  answer cache, next address tried after a failed connect (`HTTPDnsSettings`, `HTTPFetcher::setDnsSettings`).
- TLS bypass flag: `HTTPFetchRequest::tlsBypass` (default off) and the `TLSBypass` setting for accepted HTTPS connections
  (default off); DoH requests always use it. Effective only with a BoringSSL that has record-version support.
- `HTTPFetchRequest::connectAddress` (connect to a given IP, Host / SNI / certificate keep the URL host), `HTTPFetchResponse::connectFailed`.
- `rizweb -fetch` flags `-doh`, `-dns`, `-doh-url`, `-bypass`. 13 new tests (56 in total).

## 2.3.0 (continues the 2.2.0 numbering of master)
- Async responses: `res.defer()` / `AsyncResponse`; an unanswered deferral ends with `504` after `AsyncTimeout`.
- Worker pool for blocking handlers: `web.offload()`, `WorkerReply`, `WorkerThreads` / `WorkerQueue` (`503` when full).
- Responses are built in pooled buffers and sent with one `writev` (no `std::string` on the response path).
- Release workflow runs on all six targets; version is read from `clsVersion.h`; netRectorClient builds with a stock BoringSSL.
- New tests (43), `tools/benchDynamic.sh`, README benchmarks re-measured.

## up to 2.2.0
- HTTP client (`HTTPFetcher`, blocking and async), uploads (multipart, chunked, progress), `Validator`, `Escape`,
  security headers, file cache, installable static library package, BoringSSL without patch.
