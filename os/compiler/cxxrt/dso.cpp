/* dso.cpp -- its address tells __cxa_atexit to which program or library a destructor belongs.
 * Where there is a crtbegin.o, that one has it and this file is not taken out of the archive. */
extern "C" __attribute__((visibility("hidden"))) void *__dso_handle;
void *__dso_handle = nullptr;
