/* Native side of tests/managed_pinvoke.sh: a program that names its managed assembly as a string,
 * the way a .NET apphost does, so that anywin --list reads the assembly's P/Invokes. */
static const char managed[] __attribute__((used)) = "ManagedPinvokeProbe.dll";

int main(void)
{
    return managed[0] == 'M' ? 0 : 1;
}
