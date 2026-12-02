/* macOS has no Linux virtual-console or fbdev sink. This backend remains in
   the source manifest for platform completeness, but the framebuffer target
   is disabled on macOS; graphical readers use the GTK host instead. */

#include "cutil.h"
#include "display_sink.h"

DDisplay *d_display_console_open(const char *spec, char **error)
{
    (void)spec;
    if (error) *error = d_strdup("the macOS build has no console framebuffer display");
    return NULL;
}

void d_display_console_restore(void)
{
}
