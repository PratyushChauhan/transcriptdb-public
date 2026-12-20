// The doctest runner shared by every test_<module> executable.
#include <cfloat>  // doctest uses DBL_EPSILON but does not include it (breaks macOS libc++ builds)
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
