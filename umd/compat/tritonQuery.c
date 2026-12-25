/* SPDX-License-Identifier: MIT */
/* Keep the pinned query implementation intact. Its discard helper always
 * invalidates the whole object, even for a list of dirty rectangles. */
#define tritonDiscard tritonDiscardWhole
#include "../vendor/triton/tritonQuery.c"
#undef tritonDiscard

void APIENTRY
tritonDiscard(D3D10DDI_HDEVICE device, D3D11DDI_HANDLETYPE type,
              VOID *object, const D3D10_DDI_RECT *rects, UINT count)
{
    /* A discard is a hint. As in DXVK DiscardView1, skip partial hints
     * rather than destroying other glyphs in the same atlas. */
    if (rects != NULL && count != 0u)
        return;

    tritonDiscardWhole(device, type, object, rects, count);
}
