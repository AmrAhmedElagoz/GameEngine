// F0.5: a UBSan finding must stop the program. Run by build.ubsan_stops
// (tests/build/CMakeLists.txt) in builds with GE_SANITIZERS containing "undefined".

#include <climits>
#include <cstdio>

int main(int argc, char**)
{
    int value = INT_MAX - 1 + argc;  // INT_MAX: ctest passes no arguments
    value += argc;                   // signed overflow: undefined behavior
    std::printf("continued after undefined behavior: %d\n", value);
    return 0;
}
