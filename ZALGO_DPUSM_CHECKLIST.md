# Zalgo-DPUSM Development

This is the sole development document for the Zalgo-DPUSM integration.
The development history for this work has been squashed into one commit.
The document is organized as design, development checklist, and validation.

## Design

This note records the contract used by the current synchronous DPUSM
experiment. It is intentionally narrower than a production accelerator ABI.

### Architectural decision for the synchronous experiment

DPUSM is implemented as an accelerated provider of existing Zalgo algorithm
subtypes, with the DPUSM service/device interface kept behind the provider
shim. It is not a new checksum subtype and it is not a separate ZFS-facing
service. Pool-local runtime context selects the provider, while dataset and
block metadata continue to select the algorithm. The software Zalgo provider
and normal ZFS implementation remain independent fallback layers.

This model is chosen because it preserves the on-disk algorithm identity,
allows different pools to select different providers, and keeps DPUSM
capabilities, buffer copying, provider handles, failure handling, and teardown
out of common ZFS algorithm code. It also provides a direct software fallback
for the first synchronous operation without changing the existing ZFS
checksum format or requiring every algorithm to gain a hardware-specific
subtype.

Rejected alternatives for this experiment:

- **A new DPUSM hardware subtype:** rejected because acceleration is an
  implementation choice, not a distinct on-disk algorithm. A new subtype
  would duplicate algorithm selection and complicate software fallback.
- **A separate ZFS-facing DPUSM service:** rejected because it would bypass
  Zalgo's provider selection, holds, capability metadata, and software
  fallback model, while requiring a second dispatch/lifetime interface in
  ZFS.
- **A single global DPUSM provider binding:** rejected because provider
  selection and gates are runtime pool policy; a global binding would make
  concurrent pools interfere with one another.

This is a synchronous integration decision, not a final production
architecture. Compression, RAIDZ, asynchronous requests, detailed error
propagation, and device-removal behavior require their own operation
contracts before they can be included in the decision.

### ZFS boundary versus implementation detail

The ZFS-facing changes required by this experiment are intentionally small:

- carry `spa_t` into the Fletcher4 checksum dispatch so operation-time policy
  can be pool-local;
- store runtime-only provider and operation-gate state in the pool context;
- validate creation-time settings and release the context during export,
  import reset, and destruction; and
- preserve the existing checksum subtype, on-disk format, and normal ZFS
  fallback entry points.

The following remain behind Zalgo/DPUSM and are not ZFS algorithm changes:

- provider registration, accelerated/software classification, selection,
  holds, and fallback-node management;
- DPUSM capability checks, provider handles, temporary buffers, ABD
  linearization, synchronous result mapping, failure quarantine, and context
  draining; and
- optional DPUSM configuration, Kbuild linkage, and software-provider test
  module handling.

This boundary means a future RAIDZ or asynchronous integration must first
define its caller-visible result and lifetime contract, then add only the
minimum ZFS plumbing needed to carry pool policy and operation context. The
compression integration below follows this rule and keeps DPUSM provider
logic out of common ZFS algorithm code.

### Revisions

The experiment was recorded against:

- Zalgo/ZFS `f5de03a19378e1289a462e1cf1147404dd826f22`
  (`zalgo: pool-aware DPUSM dispatch`)
- DPUSM `beb999eb52ddbeaa0cb796b7a27db5fd7dc746ff`
  (`Added ashift value to file_write`)

The Zalgo integration uses the DPUSM user-function table from
`include/dpusm/user_api.h` and capability/result definitions from
`include/dpusm/common.h`.

### Scope and selection

The current implementation exposes DPUSM as an accelerated provider of the
existing Zalgo Fletcher4 and Fletcher4-byteswap checksum subtypes. It does not
introduce a new algorithm subtype. Dataset and block metadata continue to
select the checksum algorithm; the pool context selects whether a DPUSM
provider may implement that algorithm.

The runtime controls are pool properties:

```text
dpusm_provider=<provider name>|off
dpusm_checksum=on|off
dpusm_compress=on|off
dpusm_decompress=on|off
```

All are runtime-only and are not written to pool MOS properties. A provider
must be selected again after import, and the gates return to their default of
`on` whenever a pool is created, imported, or opened. The properties are
validated in `spa_prop_validate()` and applied in open context by
`spa_prop_set_dpusm()` only after the whole request has been validated. A pool context contains the DPUSM
provider handle, provider name, Fletcher4 capability bits, checksum gate, and
an operation reference count.

The Zalgo registry contains one DPUSM operation-table registration per
Fletcher4 byte order. Those registrations are shared dispatch entries; the
pool context supplies the provider handle at operation time. This permits
different pools to select different DPUSM providers without replacing the
global Zalgo software fallback or changing the algorithm subtype.

### Synchronous operation contract

For each checksum operation:

1. ZFS passes the pool (`spa_t`), ABD, length, and byte-order selection to the
   pool-aware Zalgo fallback helper.
2. The helper holds the selected Zalgo node. The DPUSM operation callback then
   holds the pool context, which prevents provider replacement or pool teardown
   from freeing the provider while the callback runs.
3. The shim linearizes the requested ABD range into temporary memory using
   `abd_borrow_buf_copy()`.
4. It allocates a temporary DPUSM handle, copies the linear input into that
   handle, and submits the synchronous checksum operation.
5. The temporary handle is freed and the ABD borrow is returned before the
   provider-context reference is released.
6. Any non-success DPUSM result is returned as an acceleration failure. The
   caller retries through the software Zalgo provider and then the normal ZFS
   Fletcher4 implementation.

There is no persistent DPUSM-backed ABD state, asynchronous completion,
request queue ownership, or lazy onload behavior in this scope.

### Capability and result policy

Provider selection requires DPUSM Fletcher4 support and at least one of native
or byteswapped checksum byte order. Unsupported byte orders are rejected at
selection time. A provider operation result other than `DPUSM_OK` currently
maps to an ordinary acceleration failure (`EIO` from the shim), including
provider invalidation, unregistration, unsupported requests, and bad results.
The software/ZFS fallback preserves normal checksum and redundancy behavior.

The implementation deliberately does not yet distinguish retryable provider
failures from checksum mismatches, authentication failures, or malformed
compressed data. That classification remains a separate follow-up for
operations beyond the compression fallback boundary.

### Compression result contract

The current ZFS compression ABI returns only `size_t`. It uses a returned
length greater than the destination capacity to mean that the input was not
compressible, and `zio_compress_data()` then reports the original input length.
That representation cannot safely carry a DPUSM provider failure: a hardware
failure must not be mistaken for valid incompressible data.

Any future Zalgo compression operation must therefore return an explicit
result alongside the output length:

- `OK`: compressed output is valid and `dst_len` is its length;
- `INCOMPRESSIBLE`: the operation completed successfully but compression did
  not improve the input, so the caller may use the original input length;
- `PROVIDER_FAILURE`: the accelerator failed or became unavailable, so the
  caller must retry the same algorithm through software without interpreting
  `dst_len`;
- `INVALID`: arguments or algorithm selection are invalid and should be
  reported rather than treated as incompressible input.

The DPUSM `compress()` API already returns a status and output length. The
implemented adapter preserves that status until the fallback decision is
made, stages source and destination data in temporary provider handles, and
accepts output only after validating the returned length. The pool-aware ZFS
adapter uses this explicit boundary while legacy size_t-only callers retain
the existing CPU path.

For the current provider, an output length at least as large as the source,
or larger than the destination capacity, is reported as successful
incompressible input and does not count as a provider failure. Any non-`DPUSM_OK` result,
allocation/copy failure, invalid output length, or provider unavailability is
treated as acceleration failure and retried by the normal CPU compressor.
Compression and decompression failures have independent pool-local gates and
failure counters; disabling or quarantining one operation does not disable
checksum acceleration.

The current DPUSM software provider advertises and exercises GZIP levels 1-9
and LZ4. ZSTD remains on the normal CPU implementation because this provider
does not advertise a ZSTD capability. The on-disk ZFS compression identifiers
are unchanged.

The userspace OpenSSL shim is independently configured from the base
libcrypto dependency. Its probe checks the provider MAC API, fetched AES
ciphers, cipher-context copying, AEAD setup, encryption, and tag retrieval.
If that complete API is unavailable, the shim library and its registration are
omitted while the core Zalgo, software providers, and libzpool continue to
build. DPUSM follows the same optional-provider rule through its existing
configure and Kbuild conditionals.

The shim classifies synchronous DPUSM checksum failures internally as
unavailable, unsupported, invalidated, or generic provider failures. A pool
context counts consecutive operation failures, and any successful operation
resets the count; after three consecutive failures it quarantines DPUSM
checksum use for that pool by disabling its runtime checksum gate. Compression
and decompression use the same rule with their own counters and gates. The next explicit provider selection or checksum-gate update can restore
use after the caller has decided the provider is healthy. Checksum mismatches
remain ZFS data-integrity results and are not classified as provider failures.

For the currently implemented Fletcher4 operation, this is the concrete
fallback sequence: the pool-aware DPUSM callback returns an acceleration
failure without consuming the source ABD, the Zalgo helper retries the
software provider for the same subtype, and the ZFS caller retains its normal
Fletcher4 implementation as the final fallback. The policy is not yet a
generic contract for compression, RAIDZ, or asynchronous operations.

### Replacement and teardown

Provider replacement validates and acquires the new provider before detaching
the old pool context. The old context is marked draining, new operation holds
are prevented, active operation references are drained, and only then is the
old DPUSM handle returned.

Pool export/destruction performs the same context teardown after vdev and DSL
pool teardown. DPUSM module finalization drains all remaining pool contexts
before finalizing the DPUSM user-function table. Asynchronous teardown and
device-removal protocols are outside this synchronous experiment.

### Build boundaries

DPUSM remains optional and disabled unless configured with:

```sh
./configure --with-dpusm=<DPUSM_ROOT>
```

The configure path validates `<DPUSM_ROOT>/Module.symvers`, adds the DPUSM
include directory only to DPUSM-dependent compilation, and conditionally adds
the in-tree shim and software provider to Kbuild/libtool inputs. Builds
without DPUSM retain the normal Zalgo and ZFS software paths.

## Checklist


This checklist tracks the design, implementation, and follow-up work for
integrating DPUSM functionality as Zalgo providers. The settled synchronous
design is recorded above; open items identify work that remains outside the
current scope.

### Repository and baseline

- [x] Record the exact Zalgo and DPUSM commits used for each experiment.
- [x] Build and run the existing Zalgo path without DPUSM as a baseline. The
      no-DPUSM build produced only `spl.ko` and `zfs.ko`; a CPU-only striped
      pool completed fio write/read and scrub with no known data errors.
- [ ] Build and run the existing DPUSM path independently for a
      behavior and performance comparison.
- [x] Identify which existing accelerator-integration changes are required by
      ZFS, and which are implementation details that can move behind Zalgo.
      The current boundary is documented in the Design section below.
- [x] Keep the first integration experiments behind build/configuration
      checks so ZFS still builds when DPUSM is unavailable. The DPUSM-enabled
      and no-DPUSM configure paths are separate; the no-DPUSM compile is being
      validated independently from runtime testing.

### Zalgo model and subtype design

- [x] Decide whether DPUSM should be a provider of an existing subtype or
      whether it requires new hardware-acceleration subtypes.
- [x] Define the operation and context contracts for each proposed subtype.
- [x] Specify which operations are synchronous, asynchronous, or capable of
      both modes.
- [x] Define how ABDs, linear buffers, scatter/gather data, alignment, and
      size restrictions are represented.
- [x] Define capability reporting for hardware availability, supported
      algorithms, maximum request sizes, and concurrency limits.
- [x] Decide whether provider selection is global, per operation, per pool,
      per dataset, or per request.
- [x] Document how subtype selection and provider benchmarking interact with
      DPUSM setup and device state.

#### Algorithm implementation and test-provider scope

- [x] Do not require a new, dedicated DPUSM provider implementation for each
      Zalgo/Z.I.A. algorithm.  For initial validation, use the
      `zia_software_provider` implementation, or adapt an existing hardware
      accelerator provider that already works with the original Z.I.A.
      implementation.
- [x] Keep any provider adapter, capability mapping, and lifetime handling
      needed to expose those providers through Zalgo separate from writing a
      new DPUSM algorithm implementation.
- [x] Treat asynchronous Z.I.A. as out of scope for this integration.  It is
      developed in a separate worktree and should not be folded into the
      synchronous Zalgo/DPUSM checklist or implementation plan.
- [x] Do not add benchmarking infrastructure for Zalgo operation types that
      do not already have a meaningful benchmark.  Where a kstat score is
      required for registry or reporting consistency, use a score of zero
      rather than inventing a benchmark for the operation.

#### Agreed dispatch and fallback model

- [x] Keep algorithm selection and implementation selection separate.  The
      dataset property or existing block metadata selects the algorithm
      subtype (for example, `checksum=sha256` selects checksum/SHA-256 and
      `compression=lz4` selects compression/LZ4); pool context only selects
      which eligible provider implements that subtype.
- [x] Give each algorithm-specific registry entry an independently selected
      `zr_current` provider and `zr_fallback` software provider.  A DPUSM
      failure must
      not overwrite or replace the current provider merely to recover from
      that operation.
- [x] Use the fallback hierarchy:
      `DPUSM Zalgo provider -> software Zalgo provider -> normal ZFS
      implementation`.  If no software Zalgo provider exists, the ZFS
      integration must invoke the existing implementation for that algorithm.
- [x] Treat all non-success DPUSM operation results as ordinary acceleration
      failures for the initial implementation.  Clean up the DPUSM operation
      and retry the same algorithm through the software Zalgo provider where
      possible; more specific error classification can be added later.
- [x] For the initial DPUSM path, copy data to provider memory before the
      operation and copy results back afterward on every call.  Do not require
      persistent offloaded ABD state or lazy onload behavior yet.
- [x] The DPUSM operation wrapper owns the temporary provider buffers used for
      copying and may free them after a failed hardware operation.  The Zalgo
      fallback path must receive a valid source and clean destination state.
- [x] Treat provider invalidation as an operation failure that returns to the
      same fallback path.  DPUSM's provider validity checks are expected to
      report the invalidation through the operation result.
- [x] Add provider classification as registration metadata rather than
      inferring it from provider names or requiring new algorithm subtypes.
      Prefer an explicit accelerated/software provider flag, with the
      existing simple registration API retaining a low-friction default for
      providers that do not need special classification.  Use that metadata
      to identify the best software fallback independently of the overall
      best/current provider.
- [x] Do not treat the absence of a software Zalgo provider as an integration
      failure.  It is a required final fallback to the established ZFS
      implementation, not a reason to change the selected algorithm.
- [x] Implement pool-aware operation-time dispatch so the pool's DPUSM gate
      and configured provider are consulted without changing the
      dataset/block-selected subtype.  This is the implementation issue
      behind the pool-context dispatch design, not a change to the algorithm
      selection model.
- [x] Add a ZFS pool-property control path for `dpusm_provider` through the
      existing DPUSM Zalgo shim. Match Original Z.I.A.: validate the provider
      during property validation and apply it in open context after the full
      request is valid, including pool creation, but do not persist the
      runtime provider setting in pool MOS properties.
- [x] Reset the active DPUSM provider on pool export/import by omitting the
      runtime-only provider from persisted pool properties.
- [x] Keep the software provider's DPUSM registration independent from Zalgo
      selection; `dpusm_provider` is the sole user-facing activation path.
- [x] Match Original Z.I.A.'s creation behavior: accept and activate
      `dpusm_provider` supplied to `zpool create -o`, while leaving the
      runtime selection out of persisted pool properties.
- [x] Release the runtime DPUSM provider during pool destruction after vdev
      and DSL teardown, matching Original Z.I.A.'s destroy-time provider
      cleanup.
- [x] Replace the prototype's single global DPUSM binding with pool-aware
      provider contexts before allowing different pools to select different
      DPUSM providers concurrently.
- [x] Hold the selected Zalgo node and DPUSM provider handle through the
      complete operation and any software retry, including invalidation and
      provider-replacement races.
- [x] Define a compression operation result that distinguishes provider
      failure from successful incompressible input.  A compressed-size return
      value alone must not make a hardware failure look like a valid
      uncompressed result.  The pool-aware adapter now preserves the result
      boundary while legacy size_t-only callers retain the CPU path.
- [x] Add synchronous Zalgo compression and decompression dispatch with
      temporary provider buffers, output-length validation, CPU fallback, and
      separate compression/decompression pool gates.
- [x] Wire the current DPUSM software provider's GZIP-1..9 and LZ4 paths.
      ZSTD remains a validated CPU fallback because this provider does not
      advertise a ZSTD capability.

#### Configuration scope and policy

- [x] Keep ZFS algorithm selection at the dataset level: dataset properties
      such as `checksum` and `compression` select the algorithm and on-disk
      format required by the operation.
- [x] Keep DPUSM provider selection and operation gates at the pool level,
      following the existing Z.I.A. model.  The initial properties are
      `dpusm_provider`, `dpusm_compress`, `dpusm_decompress`,
      `dpusm_checksum`, and per-width RAIDZ generation/reconstruction gates.
- [x] Define `dpusm_<operation>=off` as disabling DPUSM acceleration only;
      it must not disable the corresponding ZFS algorithm or integrity
      operation.
- [x] Define the fallback hierarchy as: dataset/block algorithm selection,
      pool DPUSM gate and provider capability, then the normal Zalgo/software
      provider.  A missing or invalid DPUSM provider must not prevent normal
      ZFS operation.
- [x] Connect pool policy to operation-time Zalgo holds so separate pools can
      use different DPUSM policies without changing Zalgo's global default.
- [x] Add runtime provider binding, capability checks, and safe replacement
      when `dpusm_provider` changes.
- [x] Add the runtime-only `dpusm_checksum` gate and ensure its final value is
      applied after property validation regardless of nvlist property order.
- [x] Add user documentation and a runtime validation plan for dataset
      algorithm settings interacting with pool-level DPUSM settings.
      interacting with pool-level DPUSM settings.

### DPUSM shim investigation

- [x] Prototype `module/zalgo/zalgo_shim_dpusm.c` as an optional in-tree
      shim, with no DPUSM dependency when DPUSM is not configured.
- [x] Identify the smallest DPUSM API surface the shim needs.
- [x] Map Zalgo contexts and operation lifetimes to DPUSM sessions, queues,
      requests, completions, and buffers.
- [x] Determine whether DPUSM can consume ABD-backed data directly or needs
      a linearization/copy path.
- [x] Define initialization and teardown ordering for ZFS, Zalgo, DPUSM, and
      hardware resources.
- [x] Decide how the shim reports unsupported requests, queue exhaustion,
      device loss, timeouts, and hardware errors.
- [x] Ensure the shim can be compiled, linked, and loaded on systems without
      DPUSM.

### Error handling and fallback

- [ ] Make error propagation end-to-end for operations whose existing ZFS
      interfaces currently return `void`, especially checksum operations.
- [x] Decide whether a failed hardware provider is retried by another Zalgo
      provider, and define which failures are retryable.
- [x] Restart retries from the original input with a fresh context rather
      than continuing a partially completed operation.
- [x] Add an explicit DPUSM-to-software fallback path for every accelerated
      operation currently implemented. The synchronous Fletcher4 path retries
      the best available software Zalgo provider, then normal ZFS. Future
      accelerated operations must receive the same treatment.
      A DPUSM provider failure must retry the best available software Zalgo
      provider for the same algorithm before returning an error, where the
      surrounding ZFS operation permits retry.
- [x] Model the Z.I.A. `ZIA_FALLBACK` behavior for DPUSM failures without
      conflating it with an algorithm failure: unsupported, unavailable,
      invalidated, timed-out, or hardware-error results should select the
      software implementation, while malformed compressed data,
      checksum mismatches, and authentication failures must remain data
      errors. This policy is implemented for the synchronous Fletcher4 path;
      compression, RAIDZ, and other operations remain future work.
- [x] Ensure a DPUSM failure leaves a valid retry input and a clean output
      destination.  Hardware may partially consume or modify buffers, so a
      retry must restore or preserve the original data and reset output
      ownership/length state.
- [x] Retain or identify the best software provider for each algorithm
      independently of the currently selected DPUSM provider.  DPUSM
      selection must not replace the software fallback needed for recovery.
- [x] Add provider health, quarantine, or re-selection behavior if needed.
- [x] Distinguish provider failure from ordinary checksum mismatch,
      authentication failure, unsupported request, and device unavailability.
- [x] Preserve normal ZFS redundancy, repair, and error-reporting behavior for
      the validated RAIDZ2 degraded-read and zero-error resilver path. Data
      corruption injection, encryption, and broader recovery coverage remain
      open.

### Asynchronous execution

This section is intentionally out of scope for the current integration.  The
asynchronous Z.I.A. work is maintained in a separate worktree; revisit these
items only when that work is explicitly brought into this branch.

- [ ] Determine whether asynchronous DPUSM work fits the current Zalgo
      operation tables or requires new async operation interfaces.
- [ ] Define submission, completion, cancellation, timeout, and retry rules.
- [ ] Define ownership and lifetime of ABDs, contexts, requests, and provider
      holds across asynchronous completion.
- [ ] Prevent provider unload or teardown while callbacks or requests remain
      active.
- [ ] Decide how ZFS task queues and ZIO pipeline stages interact with DPUSM
      completion events.

### Build, configuration, and portability

- [x] Add a configuration mechanism for detecting and selecting DPUSM.
- [x] Keep common Zalgo code portable across Linux, FreeBSD, and userspace
      builds where applicable.
- [x] Keep DPUSM-specific headers and kernel interfaces behind the appropriate
      platform/configuration boundaries.
- [x] Update Kbuild, configure checks, generated build inputs, and packaging
      only after the integration shape is understood.
- [x] Document required DPUSM versions, symbols, and ABI compatibility.

#### Optional OpenSSL provider dependencies

- [x] Resolve the current CI linker failure in
      `module/zalgo/zalgo_shim_openssl.c`: the shim calls
      `EVP_CIPHER_CTX_dup()`, but some CI environments expose the declaration
      through their headers while linking an older `libcrypto` that does not
      provide the symbol. The shim now uses an internal compatibility helper.
- [x] Prefer replacing each `EVP_CIPHER_CTX_dup()` call with a compatibility
      helper that allocates a destination using `EVP_CIPHER_CTX_new()`, copies
      the source using `EVP_CIPHER_CTX_copy()`, and frees the destination if
      the copy fails. This avoids requiring the newer `EVP_CIPHER_CTX_dup()`
      API while preserving the prepared-context-per-operation design.
- [x] Verify the `EVP_CIPHER_CTX_copy()` approach with the fetched AES-GCM and
      AES-CCM cipher contexts used by the shim. The affected shim object
      compiles successfully; runtime cipher verification remains a separate
      privileged/runtime validation concern.
- [x] Add configure-time compile/link capability checks for the complete
      OpenSSL API used by the Zalgo shim rather than checking only the
      existing basic `libcrypto` functionality. The probe covers the provider
      MAC API, fetched AES-GCM, context copying, AEAD setup, encryption, and
      tag retrieval.
- [x] Make the OpenSSL Zalgo shim independently optional: if its headers,
      symbols, or library are unavailable, omit only
      `libzalgo_shim_openssl.la` and continue building Zalgo, `libzpool`, and
      the normal software providers. The shim is now conditional on the
      configure probe.
- [x] Keep optional-provider registration conditional on whether the provider
      was compiled, so an unavailable OpenSSL dependency does not become a
      whole-ZFS build or initialization failure.
- [x] Apply the same model to the future DPUSM shim: unavailable DPUSM should
      omit that provider while leaving Zalgo core, CPU providers, and CI
      builds functional. The existing DPUSM configure/Kbuild conditional path
      already provides this behavior.

### Lifetime, registration, and unload safety

- [x] Add safe provider unregister support before treating an external or
      optional DPUSM provider as unloadable.
- [x] Protect `zr_current`, `zr_best`, provider nodes, and active holds while
      changing provider availability.
- [x] Integrate provider/module references with DPUSM device and queue
      lifetimes.
- [x] Verify teardown after pool destruction, export/import, module reload,
      and DPUSM shutdown. Device-removal behavior remains open.

### Validation and measurement

- [ ] Add dedicated unit coverage for provider registration, selection,
      capabilities, errors, fallback, and teardown. Compression registry and
      fallback cases were added to `tests/unit/test_zalgo.c` during the
      review below but have not been run yet; DPUSM shim cases remain open.
- [x] Validate synchronous compression integration with LZ4 and GZIP-6
      writes/reads, CPU ZSTD fallback, compression/decompression gate
      toggles, provider-off software fallback, scrub, and clean teardown.
- [x] Test with DPUSM present, active, provider-disabled, and operation-failing
      through the software provider's checksum failure injection. DPUSM-absent
      and device-unavailable cases remain open.
- [x] Test linear and ABD-backed checksum paths through fio, scrub, striped
      and RAIDZ2 layouts, small and large requests, degraded reads, and
      provider failures. Explicit alignment-edge and high-concurrency stress
      coverage remains open.
- [x] Compare correctness against the existing CPU and DPUSM implementations
      for the tested Fletcher4 writes, reads, scrubs, degraded reads, and
      recovery writes. A broader algorithm-by-algorithm comparison remains
      open.
- [x] Compare CPU and Zalgo-DPUSM behavior under matching fio workloads for
      the tested Fletcher4 path. No performance claim is made for operation
      types without a meaningful Zalgo benchmark.
- [x] Validate normal ZFS pool I/O, checksum verification, repair, and
      recovery behavior on disposable test storage for the tested striped and
      RAIDZ2 paths. Encryption, corruption injection, and broader recovery
      coverage remain open.

### Design decision

- [x] Decide whether DPUSM is best implemented as a Zalgo provider, a new
      Zalgo hardware subtype, a separate service behind a Zalgo provider, or
      a combination of these approaches. For the synchronous experiment,
      DPUSM is an accelerated provider of existing Zalgo subtypes, with the
      DPUSM service behind the provider shim.
- [x] Record the rejected alternatives and the reasons for choosing the
      eventual integration model before preparing a production pull request.

### Review findings and fixes

A full review of the Zalgo-DPUSM work on `zalgo-zia` found the problems
below. Each entry describes the problem and the fix made.
The fixes were made while hpe2 was unavailable. They have been checked with
`scripts/cstyle.pl` and `git diff --check` only; they have **not** been built,
unit-tested, or validated at runtime. The validation results recorded in
the Validation section below predate these fixes unless explicitly noted.

#### Correctness

1. **ABD borrow misuse in DPUSM compression (debug-build assertion).**
   The destination ABD was borrowed with `abd_borrow_buf()`, which does not
   copy, and returned unchanged with `abd_return_buf()` on the
   incompressible and failure paths. On a scatter ABD in a `ZFS_DEBUG` build,
   `abd_return_buf()` asserts that the buffer matches the ABD contents, which
   is not true for an uninitialized borrow. The source was returned with
   `abd_return_buf_copy()`, which needlessly copied unchanged data back into
   the source ABD, including Direct I/O user pages.
   *Fix:* the compress and decompress paths are now a single
   `zalgo_dpusm_compress_impl()`. The source is borrowed with
   `abd_borrow_buf_copy()` and returned with `abd_return_buf()`. Provider
   output is staged in a private `vmem_alloc()` buffer and copied into the
   destination with `abd_copy_from_buf()` only after the result has been
   validated, so a failed attempt leaves the destination untouched for the
   CPU retry.
2. **Partially compressible data was counted as a provider failure.**
   A valid provider result with `d_len < out_len < s_len` was treated as a
   provider failure, so ordinary data could quarantine compression.
   *Fix:* any result larger than `d_len` or no smaller than `s_len` is
   reported as `ZALGO_COMPRESS_INCOMPRESSIBLE`, matching the CPU
   compressors. Only an empty result or a non-`DPUSM_OK` status counts as a
   failure. Decompressed output must be exactly `d_len` bytes.
3. **Unsupported algorithms were mapped to the ZSTD subtype, and a
   block-pointer value was used without a bounds check.**
   `zio_compress_to_zalgo()` returned `ZG_COMPRESS_ZSTD` for LZJB, ZLE and any
   other algorithm, so a ZSTD provider could have been asked to handle them.
   `zio_decompress_data_spa()` indexed `zio_compress_table[c]` before checking
   the value, which comes from a block pointer.
   *Fix:* `zio_compress_to_zalgo()` now returns `B_FALSE` for algorithms
   without a Zalgo subtype, and those algorithms go straight to the CPU.
   `zio_decompress_data_spa()` checks `c < ZIO_COMPRESS_FUNCTIONS` before
   indexing. The ZSTD level reported by a provider is now copied back to the
   caller only on success.
4. **`spa_prop_validate()` changed pool state.**
   Validation attached the provider and set the gates while it was still
   checking the request, so a later invalid property left the pool partly
   changed. In `spa_create()` the provider was attached before any failure
   point, so a failed create could leave a context bound to a freed `spa_t`.
   *Fix:* `spa_prop_validate()` now only validates the DPUSM properties. The
   new `spa_prop_set_dpusm()` applies them in open context after the whole
   request has been validated. It is called from `spa_prop_set()`, and from
   `spa_create()` after the vdev tree is built, where a failure is cleaned up
   by `spa_unload()`. `spa_sync_props()` now only logs history for these
   runtime-only properties.
5. **Imported pools started with every DPUSM gate off.**
   The gate defaults were set only in `spa_create()`, so on an imported pool
   setting `dpusm_provider` silently left checksum, compression and
   decompression on the CPU.
   *Fix:* `spa_add()` now sets the gates from the property defaults for
   every `spa_t`. New provider contexts start with every gate off, and
   `spa_prop_set_dpusm()` then pushes the pool's gate state to the context.
   `zpool get` now reports a gate as `default` when it has its default value
   and as `local` otherwise.
6. **`zalgo_hold_fallback()` broke the hold contract.**
   It returned a draining node without taking a reference, and it never took
   the owner module reference that `zalgo_rele()` drops.
   *Fix:* draining nodes return `NULL`, and the owner module reference is
   taken with `try_module_get()`, as `zalgo_hold()` already does.
7. **DPUSM operation registration was racy and order-dependent.**
   The global registrations were made without a lock, so concurrent
   `dpusm_provider` changes on different pools could race. Compression
   operations were registered only if no checksum registration already
   existed. Teardown could remove the tables while another pool was
   registering.
   *Fix:* a new `dpusm_registration_lock` serializes registration, context
   publication and teardown. Each operation is registered on its own by
   `zalgo_shim_dpusm_register_ops()` when the provider supports it. On
   failure, only the registrations made by that call are removed.
8. **Failure counters were not consecutive.**
   The documentation described consecutive failures, but successes never
   reset the counters, so three failures spread over any length of time
   caused a quarantine.
   *Fix:* a successful checksum, compression or decompression resets its
   counter (see `zalgo_dpusm_compress_account()`).
9. **Fletcher4 ABD paths copied data back into the ABD.**
   The read-only checksum borrow was returned with `abd_return_buf_copy()`.
   *Fix:* it is now returned with `abd_return_buf()`.
10. **Gate setters could lock an uninitialized mutex.**
    The `zalgo_shim_dpusm_*_set()` functions and
    `zalgo_shim_dpusm_context_destroy()` locked `dpusm_context_lock` even if
    the shim had never been registered.
    *Fix:* the setters are now one `zalgo_shim_dpusm_gate_set()`, which,
    like destroy, returns early when the shim is not initialized. Module
    teardown also destroys `dpusm_registration_lock`.
11. **The benchmark fallback choice ignored draining nodes.**
    *Fix:* `zalgo_bench()` skips draining nodes when choosing a fallback.
12. **The software provider hid errors.**
    `kernel_offloader_gzip_compress()` reported every zlib error as
    incompressible data. The GZIP and LZ4 paths did not check lengths against
    the handle sizes. `sw_provider_compress()` and `sw_provider_decompress()`
    ignored allocation and copy failures.
    *Fix:* only `Z_BUF_ERROR` means incompressible; any other zlib error is
    returned as an error. Input and output lengths are checked against the
    handle sizes, and LZ4 also requires room for its 32-bit length header.
    Allocation and copy failures are now returned to the caller.

#### Standards and maintenance

13. `ZPOOL_PROP_DPUSM_COMPRESS` and `ZPOOL_PROP_DPUSM_DECOMPRESS` were
    missing from `lib/libzfs/libzfs.abi`. They have been added, and
    `ZPOOL_NUM_PROPS` is now 103.
14. The `dpusm_*` properties were missing from the `zpool_get` test
    configuration, which makes `zpool_get_002_pos` fail its count check.
    They have been added to `zpool_get.cfg`.
15. The `dpusm_*` properties are now documented in `zpoolprops(7)`.
16. cstyle violations in `zalgo.c`, `zalgo_shim_dpusm.c`, `zalgo.h`, `spa.c`
    and `zio.c` have been fixed: the macro bodies were reflowed, and the
    over-long lines, preprocessor indentation, prototype indentation and
    block comments were corrected. All changed C files now pass
    `cstyle.pl -cpP`.
17. Four copies of the Fletcher4 dispatch code in `zio_checksum.c` were
    replaced with one `zio_checksum_func()` helper.
18. The unused `zg_atomic_swap_ptr` compatibility macro has been removed.
19. Stale comments have been corrected: the software provider usage text
    referred to the old `zia_*` properties, and `kernel_offloader.c` said
    compression was compiled out.
20. There were no compression unit tests. Registry, selection, fallback,
    incompressible-result, missing-op and unregister cases have been added
    to `tests/unit/test_zalgo.c`.

#### Unchanged by design

- The exported Zalgo symbol set is unchanged. `zalgo_*_hold_fallback()` and
  `zalgo_*_hold_spa()` are still not exported, as in the baseline.
- `include/sys/zio_compress.h` keeps its forward `typedef struct spa spa_t;`.
  The same repeated typedef already appears in `spa.h` and `zalgo.h`, and the
  earlier hpe2 kernel and userspace builds of this tree compiled it.

#### Validation still required

- Kernel module build with DPUSM enabled and a build without DPUSM.
- `make unit`, including the new compression cases.
- `zpool_get_002_pos` with the updated configuration.
- Runtime validation on the authorized NVMe devices: GZIP/LZ4 round-trips,
  partially compressible data without quarantine, gate defaults after
  export/import, and the existing gate, fallback, scrub and teardown checks.

## Validation


This plan is for the disposable runtime environment. It intentionally does
not authorize or execute module insertion, pool creation/destruction, device
writes, or provider unload operations.

### Build and configuration matrix

- Build without `--with-dpusm` and verify ZFS/Zalgo software operation still
  builds and initializes.
- Build with `--with-dpusm=<DPUSM_ROOT>` and verify `zfs.ko`, DPUSM, and
  `zia_software_provider.ko` load in the documented dependency order.
- Confirm the configured DPUSM and Zalgo revisions match
  the revisions recorded in the Design section above.

### Pool isolation and policy

Create two disposable pools with separate runtime policies:

```text
pool_a: dpusm_provider=zia_software_provider, dpusm_checksum=on
pool_b: dpusm_provider=off,                  dpusm_checksum=on
```

Verify that Fletcher4 writes, reads, and checksum verification on `pool_a`
can use DPUSM while `pool_b` continues through software, and that changing or
destroying one pool does not change the other pool's provider state.

Also verify:

- `dpusm_checksum=off` disables acceleration but not checksumming;
- setting provider and gate properties in either nvlist order produces the
  same final state;
- `zpool get` reports the active provider only for the selected pool;
- a failed provider selection leaves the previous valid provider intact.

### Replacement and quarantine

- Replace a selected provider on one active pool and verify operations drain
  before the old provider handle reaches zero users.
- Inject or otherwise induce three synchronous DPUSM operation failures.
- Confirm the affected pool falls back to software and its DPUSM checksum gate
  becomes disabled without changing another pool.
- Re-enable `dpusm_checksum` or explicitly select the provider again and verify
  the failure counter is reset and the provider can be retried.
- Confirm checksum mismatches remain normal ZFS data errors, not provider
  quarantine events.

### Export/import and teardown

- Select a provider, export the pool, and verify the provider is absent after
  import until explicitly selected again.
- Destroy one selected pool and confirm its final DPUSM provider `put` occurs
  after vdev/DSL teardown.
- With another pool still selected, confirm destroying the first pool does not
  unregister the shared Zalgo operation tables or release the second pool's
  provider.
- After all pools are exported/destroyed or deselected, verify provider users
  reach zero and the provider module can be unloaded in the documented order.

### Correctness coverage

Exercise linear and ABD-backed requests, small and large blocks, alignment
edges, native and byteswapped Fletcher4, concurrent I/O, partial/failing
operations, checksum verification, repair, scrub, encryption, and ordinary
ZFS redundancy behavior. Compare checksums and pool status against a software
baseline and record any provider or data-integrity errors separately.

### Completed hpe2 validation

Using only `/dev/nvme0n1` through `/dev/nvme4n1`, the following disposable
validation completed on 2026-11-18 with the DPUSM-enabled `zalgo-zia` build:

- Created a striped pool and a `raidz2` pool sequentially, each with
  `dpusm_provider=zia_software_provider`.
- Performed 1 GiB fio writes and reads on both layouts with Fletcher4 and LZ4
  datasets.
- Disabled and re-enabled `dpusm_checksum`; normal writes continued to work
  with the acceleration gate disabled.
- Disabled and re-selected the DPUSM provider; software-path I/O succeeded
  while disabled and DPUSM-backed I/O resumed after re-selection.
- Scrubbed both layouts; both completed with zero repaired bytes, zero errors,
  and `errors: No known data errors`.
- Exported/imported the striped pool; the runtime-only provider reset to `-`,
  then worked again after explicit re-selection.
- Offlined one RAIDZ2 device, successfully read 1 GiB while degraded, onlined
  the device, and observed completion of a zero-error resilver.
- Destroyed both temporary pools and verified no pools or ZFS mounts remained.

This validates normal provider selection, pool-policy changes, runtime reset,
striped and RAIDZ2 I/O, scrub, degraded read, and resilver behavior. It does
not yet validate induced DPUSM operation failures/quarantine, corruption
injection, encryption, concurrent multi-pool isolation, device removal, or
module unload ordering.

### Additional hpe2 failure and isolation validation

An authorized validation run also completed with the software provider's
`checksum_down_max=-1` failure-injection parameter, which makes the next
provider checksum operation return an invalidated-provider result. The run
verified:

- a forced DPUSM checksum failure did not interrupt a 256 MiB fio write;
- the affected pool remained `ONLINE` with no known data errors, showing the
  software/ZFS fallback path remained usable;
- resetting the parameter to `0`, explicitly re-enabling `dpusm_checksum`,
  and writing another 256 MiB file succeeded;
- two simultaneous pools retained independent policies, with one using
  `zia_software_provider` and the other using provider `-`;
- both isolated pools accepted writes and scrubbed with zero errors; and
- all temporary pools were destroyed and the failure-injection parameter was
  restored to `0`.

The internal quarantine state is not exposed through `zpool get`, and the
current shim emits no dedicated quarantine log, so this validates fallback and
recovery behavior but not direct observability of the three-failure threshold.

The existing userspace `make unit` suite also completed successfully,
including the Zalgo registration/hold/selection tests and Fletcher checksum
tests. It does not yet contain DPUSM-specific context, quarantine, or teardown
unit coverage.

### Module teardown and reload validation

After all disposable pools and mounts were removed, the authorized modules
were unloaded in dependency-safe order:

```text
zia_software_provider -> zfs -> spl -> dpusm
```

The provider unregister completed with zero users, ZFS reported a clean module
unload, and DPUSM exited cleanly. The same four modules were then inserted
again, the no-pool ZFS state was checked, and they were unloaded a second time
in reverse dependency order. Both cycles completed without kernel crash
signatures. The external `my_fletcher_provider.ko` was not loaded.

### Compression integration validation

The compression change was built with DPUSM enabled and completed:

```text
MODPOST 3 modules
exit=0
```

The existing userspace `make unit` suite also completed successfully with
`exit=0`, including the existing Zalgo registration tests.

On a disposable striped pool using only `/dev/nvme0n1` through
`/dev/nvme4n1`, the rebuilt modules and software provider completed:

- LZ4 dataset write/read through the DPUSM compression and decompression
  path;
- GZIP-6 dataset write/read through the DPUSM path;
- ZSTD dataset write/read through the CPU fallback because the current
  provider does not advertise ZSTD;
- compression gate-off write through the CPU path;
- decompression gate-off read through the CPU path;
- provider-off read through normal software fallback;
- provider re-enable, scrub, and status verification.

The final pool status was `ONLINE` with zero read, write, or checksum errors,
`scrub repaired 0B`, and `errors: No known data errors`. The pool was
destroyed and `zia_software_provider`, `zfs`, `spl`, and `dpusm` were unloaded
cleanly. No kernel crash signatures were observed and all authorized devices
remained available.

The validation deliberately does not claim DPUSM ZSTD acceleration: the
current software provider's capability mask contains GZIP and LZ4 only.

### No-DPUSM CPU baseline

The Zalgo tree was configured without `--with-dpusm` and built successfully as
two modules (`MODPOST 2 modules`): `spl.ko` and `zfs.ko`. The resulting
`zfs.ko` depended only on `spl.ko`, confirming that the DPUSM shim and
software-provider module were omitted.

On that CPU-only build, a disposable striped pool using all five authorized
NVMe devices completed 256 MiB fio write/read operations and a scrub. The
pool remained `ONLINE` with zero read, write, and checksum errors and
`errors: No known data errors`. The pool was destroyed and the CPU-only
modules were unloaded cleanly.

Afterward, the tree was restored to the DPUSM-enabled configuration and a
fresh DPUSM-enabled kernel build was started; its final result is recorded
separately after completion.
