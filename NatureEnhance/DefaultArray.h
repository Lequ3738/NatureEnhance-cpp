#pragma once

namespace defaultarray {

// Resolves the runner write-inner used by the DefaultArray export (the same
// inner variable_local_array_set/array2_set call) and verifies its bytes
// against the expected GM8.0 signature. On mismatch the export keeps working
// but falls back to the marshaled gm:: variable_local_array*_set wrappers,
// trading per-element speed for compatibility with a foreign runner.
// No runner bytes are patched, so there is nothing to restore on shutdown.
bool Install();

void Uninstall();

} // namespace defaultarray
