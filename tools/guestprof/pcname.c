/*
 * pcname: names AmigaOS addresses (module, offset, function) for guestprof.py.
 *
 *   pcname                 prints the address of SysBase->ThisTask, for guestprof.py --thistask
 *   pcname FILE            names every hexadecimal address in FILE (the first word of each line)
 *   pcname ADDR [ADDR...]  names the addresses given
 *
 * Output, one line per address: "ADDR<TAB>MODULE<TAB>OFFSET<TAB>FUNCTION", with "-" where the
 * system has no name. Run it in the same boot as the samples: modules can load elsewhere after
 * a reboot.
 */
#include <proto/exec.h>
#include <exec/debug.h>
#include <exec/execbase.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char ver[] __attribute__((used)) = "$VER: pcname 1.0 (8.12.2026)";

struct DebugIFace *IDebug;

static void name(unsigned long addr)
{
    struct DebugSymbol *ds = IDebug->ObtainDebugSymbol((APTR)addr, NULL);
    if (!ds) {
        printf("%08lx\t-\t-\t-\n", addr);
        return;
    }
    printf("%08lx\t%s\t%lx\t%s\n", addr, ds->Name ? (const char *)ds->Name : "-", (unsigned long)ds->Offset,
           ds->SourceFunctionName ? (const char *)ds->SourceFunctionName : "-");
    IDebug->ReleaseDebugSymbol(ds);
}

static int hexword(const char *s, unsigned long *out)
{
    char *end;
    while (*s == ' ' || *s == '\t')
        s++;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        s += 2;
    *out = strtoul(s, &end, 16);
    return end != s;
}

int main(int argc, char **argv)
{
    struct ExecBase *sb = (struct ExecBase *)IExec->Data.LibBase;
    if (argc < 2) {
        printf("thistask %08lx\n", (unsigned long)&sb->ThisTask);
        return 0;
    }
    IDebug = (struct DebugIFace *)IExec->GetInterface((struct Library *)sb, "debug", 1, NULL);
    if (!IDebug) {
        fprintf(stderr, "pcname: no debug interface\n");
        return 20;
    }
    FILE *f = argc == 2 ? fopen(argv[1], "r") : NULL;
    unsigned long a;
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f))
            if (hexword(line, &a))
                name(a);
        fclose(f);
    } else {
        for (int i = 1; i < argc; i++)
            if (hexword(argv[i], &a))
                name(a);
            else
                fprintf(stderr, "pcname: \"%s\" is neither a file nor an address\n", argv[i]);
    }
    IExec->DropInterface((struct Interface *)IDebug);
    return 0;
}
