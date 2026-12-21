// Must NOT compile: engine code has exceptions off (D4). Built only by the
// ctest "build.no_exceptions", which passes when the compiler rejects this.
//
// Uses try/catch, not just throw: MSVC compiles a bare throw even with /EHs-c-
// and warns (C4530, an error through /we4530) only on exception handlers.
// Clang and GCC reject both.
int may_throw(int value)
{
    if (value < 0) {
        throw value;
    }
    return value;
}

int main(int argc, char**)
{
    try {
        return may_throw(-argc);
    } catch (int) {
        return 1;
    }
}
