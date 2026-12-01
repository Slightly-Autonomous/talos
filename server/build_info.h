#pragma once

namespace talos::server {

// The exact build: a release sets it to its git commit (ADR 0021), so a health
// check can prove which release is running. "dev" otherwise. Set it without
// rebuilding anything else:
//   bazel build --per_file_copt=server/build_info\.cc@-DTALOS_BUILD_ID=<commit> //server:talos_hub
const char* build_id();

}  // namespace talos::server
