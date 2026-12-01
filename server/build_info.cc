#include "server/build_info.h"

#ifndef TALOS_BUILD_ID
#define TALOS_BUILD_ID dev
#endif
#define TALOS_STRINGIFY_(x) #x
#define TALOS_STRINGIFY(x) TALOS_STRINGIFY_(x)

namespace talos::server {

const char* build_id() { return TALOS_STRINGIFY(TALOS_BUILD_ID); }

}  // namespace talos::server
