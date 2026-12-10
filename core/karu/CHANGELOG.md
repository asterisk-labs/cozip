# Changelog

Notable user-visible changes are recorded here.

## [Unreleased]

## [0.6.2] - 2026-12-07

### Added

- `make fuzz` builds libFuzzer targets for the URI, HTTP header, credential
  response and INI parsers with `KARU_FUZZ`, and CI runs each for 60 seconds.
- A test fails every allocation of a batch in turn, on the submitting thread and
  on the workers, and checks that each one reaches the caller as `KARU_ERR_NOMEM`
  and leaves the client usable.

### Fixed

- On Windows, local files and download destinations whose path reaches 260 characters
  open through the `\\?\` form instead of failing with "The system cannot find the path
  specified".

## [0.6.1] - 2026-11-30

### Fixed

- A `credential_process` `Expiration` that is not an ISO 8601 time fails with
  `KARU_ERR_CREDENTIALS` instead of keeping the credentials as if they never expired.

## [0.6.0] - 2026-11-30

### Added

- GCS `external_account` files send `credential_source.headers` with a URL subject
  token request, as written by google-github-actions/auth.
- Hugging Face revisions can contain `/` when written as `%2F`, for example
  `hf://datasets/org/repo@refs%2Fpr%2F1/file`.

### Changed

- `file://` accepts only an empty or `localhost` authority and percent-decodes its path.
- Bucket, container and account names that contain URL delimiters, spaces or control
  characters fail at resolve time. S3 puts a bucket in the host only when it is a valid
  host name; with `AWS_VIRTUAL_HOSTING=YES` any other bucket fails with
  `KARU_ERR_CONFIG`. Azure account names and endpoint suffixes are checked before they
  become the host.
- Hugging Face owner and repository names follow the Hub's naming rules.
- Responses other than 200 and 206 to a range request fail with `KARU_ERR_HTTP`.
  HTTP 501 and 505 are no longer retried.
- C++ runtime and system errors map to `KARU_ERR_IO`, or `KARU_ERR_NOMEM` when no thread
  can be started, instead of `KARU_ERR_INVALID`. `KARU_ERR_UNSUPPORTED` now reads
  "unsupported operation".
- Credential errors name the source and quote the server's error code and description.
  A failing `credential_process` reports the first line of its stderr. URLs in quoted
  text are redacted.
- The Hugging Face token file is read on a credential worker instead of the I/O thread.
- A submitted local range holds about 330 bytes until it completes, down from about
  1 KiB, and planning a batch of them takes about half as long.

### Fixed

- Block cross-origin redirects whose status line has no reason phrase when
  `KARU_HTTP_HEADERS` is set.
- Signed Azure and GCS `Date` headers no longer follow the process locale, which made
  every request fail with 403 after `setlocale()` under a non-English locale.
- Reject `/vsisubfile/` windows whose end overflows. `karu_client_read_ends` could
  return bytes from a wrapped offset.
- Paths that are not valid UTF-8 fail with an error on Windows instead of aborting the
  host process. Worker threads report exceptions and out-of-memory errors as read
  failures instead of terminating.
- Fix a use after free and a hang when a batch submission runs out of memory.
- Option names and header values are folded and trimmed in ASCII regardless of locale.
- Read the environment and credential files under non-ASCII Windows profile paths.
- Local reads and writes larger than 2 GiB work on macOS.
- A 206 body shorter than its `Content-Range` is retried and explained.
- A burst of authentication failures triggers one credential reload instead of one per
  request. The custom credential cache is pruned and bounded.
- Clamp token lifetimes from credential servers, read `external_account` files by
  top-level key, and treat an unparsable STS or GCS expiration as an error.
- On Windows, files Karu opens are no longer inherited by child processes, and a
  credential helper inherits only its own pipes and stdin.
- A forked child no longer races when two threads start reading at once.

## [0.5.1] - 2026-11-29

### Changed

- Karu is now licensed under the BSD 3-Clause License. Earlier releases remain
  under the MIT License.

## [0.5.0] - 2026-11-21

### Added

- Parallel file downloads with `karu_client_download` and `Client::download`.

### Changed

- OpenSSL uses the hashed system CA directory when available. An explicit CA
  bundle takes precedence; set `KARU_HTTP_CA_PATH` to use a directory too.

### Fixed

- Reduce DNS queries and certificate loading during concurrent HTTPS reads.
  DNS lookups run off the I/O threads and cached addresses expire after a minute.
- Reuse a bucket's reported S3 region across reads and size probes on one client.
  Without `AWS_REGION`, later batches could repeat a request to the wrong region.
- Ignore malformed S3 response regions instead of returning `KARU_ERR_CONFIG`.
- Keep credential helper pipes from being inherited by other helpers. On macOS a
  helper now inherits only stdin and stderr.
- Run credential helpers correctly when the process has stdout closed.
- Assign HTTP transfers to I/O threads in index order so serial batches can reuse
  open connections.

## [0.4.0] - 2026-09-27

### Added

- `karu_client_read_ends` / `Client::read_ends`: the first and last bytes of an object
  with its size and ETag in one round trip. The tail uses a suffix range, except on
  Azure, where it follows the head.

### Fixed

- Anonymous and SAS Azure requests send `x-ms-version: 2023-11-03`, like signed ones.
  Azure served anonymous reads as version 2009-09-19, whose unquoted ETags
  `karu_client_stat` dropped, so later reads could not be pinned with `if_match`. A SAS
  still authorizes with its own `sv`.

## [0.3.0] - 2026-09-26

### Added

- `karu_client_stat` / `Client::stat`: size and strong ETag in one probe.
- `karu_batch_get_stats` / `Batch::stats`: transfer, byte, retry and connection counters.
- Interrupted reads resume when a strong ETag pins the object version; otherwise
  they restart the range.

### Changed

- Clients now use 4 I/O threads. `KARU_IO_THREADS` accepts 1–64, capped by
  `KARU_CONCURRENCY`; set it to 1 for the previous thread count.
- `KARU_MAX_ATTEMPTS` defaults to 8 instead of 3. DNS and connection failures
  still stop after 3 attempts. All attempts share the request deadline.
- New connections resolve and shuffle addresses, adding DNS lookups.
- Reduced repeated signing, configuration parsing and worker wakeups. Receive
  buffers use 256 KiB on libcurl 8.7+ and 64 KiB on older versions.

### Fixed

- GCS range reads preserve stored gzip bytes and reject reported transformations.
- Reads reject a response ETag that contradicts a single strong `if_match`.
- Resumed reads handle servers that ignore `Range` without inflating the fallback limit.
- Response header comparisons no longer depend on the process locale.
- Inherited batches return `KARU_ERR_INVALID` after `fork()`; freeing them cannot
  wait for the parent's workers.

## [0.2.3] - 2026-09-15

### Fixed

- POSIX credential helpers use `posix_spawn` instead of running non-async-signal-safe
  setup after `fork`. Process-group timeouts and output limits remain unchanged.

## [0.2.2] - 2026-09-12

### Added

- A new "How Karu Reads" guide explains request planning, range coalescing,
  retries and credential resolution from end to end.

### Fixed

- Requests configured with `KARU_HTTP_HEADERS` reject cross-origin redirects
  before custom headers can be forwarded to another server. Same-origin
  redirects and headerless cross-origin redirects remain supported.
- Credential lookups keep the completed single-flight result alive while every
  caller copies it, closing a remaining race detected by ThreadSanitizer.

## [0.2.1] - 2026-09-10

### Fixed

- macOS discovers the host system CA bundle at runtime instead of retaining a
  certificate path from the build environment.

## [0.2.0] - 2026-09-10

### Added

- An optional planner benchmark records transfer counts, byte amplification and
  planning cost for contiguous and sparse range batches.
- C and C++ callers can override coalescing for one submitted batch without
  rebuilding the client.
- Karu sends `karu/<version>` as its default User-Agent. Set
  `KARU_HTTP_USER_AGENT` to replace it or to an empty value to omit it.
- CI measures line coverage of the C++ core and checks exact AWS SigV4, GCS
  GOOG1 and Azure SharedKey signatures against fixed vectors.
- The loopback integration suite covers range reads, size probes,
  preconditions, error mapping and credential refresh for every backend.

### Changed

- The C and C++ APIs now define which bytes may be inspected after a failed or
  short read.
- Merged HTTP ranges are scattered directly into their destination buffers;
  gaps no longer allocate staging memory or add a second copy.
- Local batches only merge ranges that overlap or touch.
- HTTP and GCS configuration use Karu-owned names. `KARU_HTTP_*` replaces the
  old transport namespace, while GCS options consistently begin with `GCS_`.
- URI paths, chaining and the C API remain compatible with 0.1.
- Credential discovery and refresh run outside the network scheduler.
  Independent paths may resolve concurrently; simultaneous requests for one
  scope share a single refresh.
- Temporary credentials refresh during the last ten percent of their lifetime,
  within a 1–60 second window. An authentication rejection invalidates the
  cached value and retries once with fresh credentials.
- Range reads and size probes now share response-state reset, `Retry-After`
  parsing and backoff behavior.

### Fixed

- Path-specific options and credential scopes stop at path boundaries, so a
  rule for `s3://data` cannot apply to `s3://data-private`.
- AWS and Source `credential_process` helpers are terminated at
  `KARU_REQUEST_TIMEOUT` and cannot return unbounded output.
- Concurrent credential lookups keep their shared refresh state alive until
  every waiting caller has resumed.
- Expired credentials are rejected instead of entering the cache.
- HTTP-date values in `Retry-After` are honored by size probes.

## [0.1.1] - 2026-09-09

### Fixed

- Linux discovers the host system CA bundle at runtime instead of retaining a
  certificate path from the build environment.

## [0.1.0] - 2026-09-09

First public release.

[Unreleased]: https://github.com/asterisk-labs/karu/compare/v0.6.2...HEAD
[0.6.2]: https://github.com/asterisk-labs/karu/compare/v0.6.1...v0.6.2
[0.6.1]: https://github.com/asterisk-labs/karu/compare/v0.6.0...v0.6.1
[0.6.0]: https://github.com/asterisk-labs/karu/compare/v0.5.1...v0.6.0
[0.5.1]: https://github.com/asterisk-labs/karu/compare/v0.5.0...v0.5.1
[0.5.0]: https://github.com/asterisk-labs/karu/compare/v0.4.0...v0.5.0
[0.4.0]: https://github.com/asterisk-labs/karu/compare/v0.3.0...v0.4.0
[0.3.0]: https://github.com/asterisk-labs/karu/compare/v0.2.3...v0.3.0
[0.2.3]: https://github.com/asterisk-labs/karu/compare/v0.2.2...v0.2.3
[0.2.2]: https://github.com/asterisk-labs/karu/compare/v0.2.1...v0.2.2
[0.2.1]: https://github.com/asterisk-labs/karu/compare/v0.2.0...v0.2.1
[0.2.0]: https://github.com/asterisk-labs/karu/compare/v0.1.1...v0.2.0
[0.1.1]: https://github.com/asterisk-labs/karu/compare/v0.1.0...v0.1.1
[0.1.0]: https://github.com/asterisk-labs/karu/releases/tag/v0.1.0
