__declspec(dllexport) unsigned ReadPage(const volatile unsigned* address) {
  return *address;
}
