#pragma once

namespace varres {

// Installs the variable-name resolver cache:
// the runner's shared name resolver behind every variable_local_* /
// variable_global_* builtin resolves names by scanning two linear tables,
// which makes name-driven GML pay O(N) per lookup. The hook keeps a byte-exact
// xxhash cache in front of the original resolver; unknown names fall through
// to it, so id assignment, name interning and the case-sensitive matching
// semantics are preserved bit for bit - only the search is replaced.
// No-op returning false when the runner bytes do not match the expected
// GM8.0 signatures, so foreign runner versions keep their native behavior.
bool Install();

// Restores the hooked runner bytes. Must run before this DLL's code
// disappears: the host frees the plugin DLLs mid-shutdown while the runner is
// still executing GML, and a leftover detour makes the very next call jump
// into the freed image (observed as the close-time hang).
void Uninstall();

} // namespace varres
