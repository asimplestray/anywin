/* A DLL with a version resource (tests/version_info_dll.rc), for tests/version_info.sh */
__declspec(dllexport) int __stdcall verdll_answer(void) { return 42; }
