// Must NOT compile: engine code has RTTI off (D4). Built only by the ctest
// "build.no_rtti", which passes when the compiler rejects this.
#include <typeinfo>

struct Base {
    virtual ~Base() = default;
};

int main()
{
    Base b;
    return typeid(b).name()[0] == 0 ? 0 : 1;
}
