/* The PWA mounts the disc before launching the renderer. File dialogs on
 * this platform are cancelled by sdl_dialog_web.c. Do not link the native
 * disc importer, its worker threads or unresolved nod entry points. */
#include "../content/content_import.h"

int mp6_import_start_image(const char *source, const char *dest)
{
    (void)source;
    (void)dest;
    return -1;
}

int mp6_import_start_folder(const char *source, const char *dest)
{
    (void)source;
    (void)dest;
    return -1;
}

void mp6_import_poll(Mp6ImportStatus *status)
{
    if (status) *status = (Mp6ImportStatus){ .state = MP6_IMPORT_IDLE };
}

void mp6_import_cancel(void) {}
void mp6_import_reset(void) {}

int mp6_import_recover_disc_root(const char *dest)
{
    (void)dest;
    return 0;
}
