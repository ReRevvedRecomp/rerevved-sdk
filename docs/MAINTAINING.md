# Maintaining the ReRevved fork

The fork is maintained for ReRevved. Read [Contributing](README.md#contributing)
for branch and review rules, and [Development](development.md) for build and
validation commands. `upstream/main` is the upstream comparison reference.

## Accepting upstream changes

1. Fetch `upstream` and identify the exact accepted upstream release commit.
2. Create a disposable integration branch from that commit.
3. Reconstruct the maintained delta as small, coherent landmark commits. Do not
   merge `upstream/main` or the previous maintained branch into the candidate.
4. Review the linear graph, complete diff, and every file deletion.
5. Build, test, and install the candidate SDK on Windows.
6. Validate consuming projects and update their exact commit and version pins
   only after the candidate is accepted.

Moving the published `main` reference requires explicit owner approval after its
consumers and collaborators have been accounted for. Do not place project
commits on `upstream/main`.

## Artifacts and releases

The `SDK artifacts` workflow accepts a full 40-character commit SHA and builds
that exact commit for `win-amd64`, `mac-amd64`, `mac-arm64`, `linux-amd64`, and
`linux-arm64`. The Windows job runs the full test suite. Unix jobs run the
mod plugin and POSIX wait tests with PowerPC tests disabled. Maintained branch checks
run the `win-amd64` and `linux-amd64` jobs. Each workflow artifact is
named `rexglue-sdk-<platform>` and contains a
`rexglue-sdk-<version>-<platform>.zip` archive.

The release and nightly workflows publish only in
`rexglue/rexglue-sdk`; this fork uses the artifact workflow above. The fork does
not publish from upstream-style `v*` tags. Creating a project tag or release
requires explicit owner approval. Consumer locks identify the exact accepted SDK
commit and installed version.
