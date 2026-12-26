// Diagnostic for tools/patches/hxcpp-cxx20.patch hunk 1.
// Scenario: windows.h included BEFORE hxcpp.h -> min/max macros already
// defined; hxcpp.h's NOMINMAX arrives too late. Under /std:c++20 the
// empty-args macro expansion breaks std::numeric_limits<T>::max()/min().
// The patch adds #undef min / #undef max right after NOMINMAX.
#include <windows.h>          // defines min/max macros (no NOMINMAX yet)
#define NOMINMAX               // what hxcpp.h does — too late for above
#include <limits>
#ifdef HX_PATCH_SIMULATE
#undef min
#undef max
#endif
int check_limits()
{
    volatile int hi = std::numeric_limits<int>::max();
    volatile int lo = std::numeric_limits<int>::min();
    return hi - lo;
}
