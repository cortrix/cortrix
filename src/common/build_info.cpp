#include "cortrix/common/build_info.h"

// CORTRIX_BUILD_GIT_COMMIT / CORTRIX_BUILD_DATE are supplied as compile
// definitions for this translation unit only (see CMakeLists.txt), so a new
// commit or date rebuilds just this file.
#ifndef CORTRIX_BUILD_GIT_COMMIT
#define CORTRIX_BUILD_GIT_COMMIT ""
#endif
#ifndef CORTRIX_BUILD_DATE
#define CORTRIX_BUILD_DATE ""
#endif

namespace cortrix {

const char* BuildGitCommit() { return CORTRIX_BUILD_GIT_COMMIT; }
const char* BuildDate() { return CORTRIX_BUILD_DATE; }

}  // namespace cortrix
