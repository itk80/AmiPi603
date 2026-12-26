// SPDX-License-Identifier: MPL-2.0
#include "guest_engine.h"

#ifdef AMB_OS4
static const char version[] __attribute__((used)) = "$VER: GuestBench 1.1 (26.12.2026)";

int _start(char *args, int length, struct ExecBase *sys)
{
    char buf[512], *argv[12];
    int argc = 0, in_word = 0;
    if (length < 0 || length >= (int)sizeof(buf)) return 20;
    for (int i = 0; i < length; ++i) {
        buf[i] = (unsigned char)args[i] <= ' ' ? 0 : args[i];
        if (buf[i] && !in_word) {
            if (argc == 12) return 20;
            argv[argc++] = buf + i;
        }
        in_word = !!buf[i];
    }
    buf[length] = 0;
    if (!parse(argc, argv)) return 20;
    exec = (struct ExecIFace *)sys->MainInterface;
    struct Library *lib = exec->OpenLibrary(exec, "dos.library", 50);
    if (!lib) return 20;
    dos = (struct DOSIFace *)exec->GetInterface(exec, lib, "main", 1, 0);
    int rc = 20;
    if (dos) {
        const struct TagItem tags[] = {{GCIT_TimeBaseSpeed, (uint32_t)(uintptr_t)&hz}, {TAG_DONE, 0}};
        exec->GetCPUInfo(exec, tags);
        output = filename ? dos->Open(dos, filename, MODE_NEWFILE) : dos->Output(dos);
        if (output) {
            rc = run();
            if (filename && !dos->Close(dos, output)) rc = 20;
        }
        exec->DropInterface(exec, (struct Interface *)dos);
    }
    exec->CloseLibrary(exec, lib);
    return rc;
}
#else
int main(int argc, char **argv)
{
    if (!parse(argc - 1, argv + 1)) return 20;
    hz = 1000000;
    output = filename ? fopen(filename, "wb") : stdout;
    if (!output) return 20;
    int rc = run();
    return fclose(output) ? 20 : rc;
}
#endif
