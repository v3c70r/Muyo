// The entry point of `doc_examples` (CMakeLists.txt, "Documentation examples").
//
// The documentation's usage examples are compiled and linked into this executable, one translation
// unit each, and never called: the check is that they still compile and link against the public
// targets, which is what keeps a guide honest when the API moves. Running them needs a device and
// is `rg_tests`' business.

int main() { return 0; }
