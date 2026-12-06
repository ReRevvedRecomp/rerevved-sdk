# Frame-input diagnostics

This reference is for SDK and renderer integrators. Frame-input observations do
not prove GPU completion, presentation, or pixel conformance. See [Runtime
integration](runtime-integration.md) for lifetime and memory contracts.

## CPU buffer versions

The D3D12 input observer supplies optional CPU buffer watch versions for
exact vertex fetches, copy geometry and submitted index prefixes. These tokens
are borrowed for the synchronous callback and identify guest bytes, not GPU
resources or completion. Consumers must match the complete range and check
validity before and after copying and on reuse. Missing, stale, inaccessible or
GPU-owned versions require the ordinary guarded reader. Writes, releases and
physical recommits invalidate the watches. Buffer metadata is limited to 4,096
ranges per frame; saturation omits tokens without evicting borrowed contexts.
The metadata is retired at swap, observer replacement/detachment and shutdown.
