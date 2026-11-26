/* listmodes: prints every display mode (ID, size, depth, name) - for picking a Workbench mode */
#include <stdio.h>
#include <proto/exec.h>
#include <proto/graphics.h>
#include <graphics/displayinfo.h>

int main(void)
{
    ULONG id = INVALID_ID;
    while ((id = IGraphics->NextDisplayInfo(id)) != INVALID_ID) {
        struct DimensionInfo dims;
        struct NameInfo name;
        if (!IGraphics->GetDisplayInfoData(NULL, (UBYTE *)&dims, sizeof(dims), DTAG_DIMS, id))
            continue;
        if (!IGraphics->GetDisplayInfoData(NULL, (UBYTE *)&name, sizeof(name), DTAG_NAME, id))
            name.Name[0] = 0;
        printf("0x%08lx %4d x %4d depth %2d  %s\n", (unsigned long)id,
               dims.Nominal.MaxX - dims.Nominal.MinX + 1, dims.Nominal.MaxY - dims.Nominal.MinY + 1,
               dims.MaxDepth, name.Name);
    }
    return 0;
}
