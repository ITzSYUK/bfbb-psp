#ifndef PSP_BUBBLE_BOUNCE_H
#define PSP_BUBBLE_BOUNCE_H
#include "xFX.h"
void psp_bubble_bounce_enable(bool enabled);
void psp_bubble_bounce_profile(bool enabled);
void psp_bubble_bounce_report();
RpAtomic* psp_bubble_bounce_render(RpAtomic* atomic, const xFXBubbleParams* params);
RpAtomic* pspFXBubbleBounceRender(RpAtomic* atomic);
#endif
