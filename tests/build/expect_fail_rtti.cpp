// Must NOT compile: engine code has RTTI off (D4). Built only by the ctest
// "build.no_rtti", which passes when the compiler rejects this.
//
// typeid and dynamic_cast go through a reference whose dynamic type is unknown:
// MSVC resolves typeid on a local object statically and accepts it, and warns
// (C4541, an error through /we4541) only when RTTI is really needed. Clang
// (with -fno-rtti, also on clang-cl) and GCC reject both.
#include <typeinfo>

struct Base {
    virtual ~Base() = default;
};

struct Derived : Base {};

const char* dynamic_name(const Base& b)
{
    return typeid(b).name();
}

bool is_derived(const Base& b)
{
    return dynamic_cast<const Derived*>(&b) != nullptr;
}

int main()
{
    Derived d;
    return (dynamic_name(d)[0] != 0 && is_derived(d)) ? 0 : 1;
}
