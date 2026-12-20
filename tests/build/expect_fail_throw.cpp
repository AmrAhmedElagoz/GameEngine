// Must NOT compile: engine code has exceptions off (D4). Built only by the
// ctest "build.no_exceptions", which passes when the compiler rejects this.
int main()
{
    throw 42;
}
