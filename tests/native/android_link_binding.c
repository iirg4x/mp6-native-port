/* Cross-link fixture: real AArch64 relocations, not a mocked linker. */
extern int puts(const char *);
int public_data = 7;
int strong_function(void) { return 11; }
__attribute__((weak)) int weak_function(void) { return 13; }
int (*strong_address(void))(void) { return strong_function; }
int (*weak_address(void))(void) { return weak_function; }
int *data_address(void) { return &public_data; }
int JNI_OnLoad(void *vm, void *reserved) { return vm != reserved; }
int probe(void) {
    return strong_function() + weak_function() + public_data + puts("fixture");
}
int GameMain(void) { return probe(); }
int mp6_android_main(void) { return GameMain(); }
void Java_org_libsdl_app_SDLActivity_nativeRunMain(void) {}
void Java_org_libsdl_app_SDLSurface_auroraNativeSetSurfaceReady(void) {}
void Java_org_libsdl_app_SDLActivity_onNativeTouch(void) {}
/* Exercise packed relative relocations, including the first and last entry. */
static int *const addresses[128] = {[0] = &public_data, [127] = &public_data};
int Java_fixture_read(int index) { return *addresses[index]; }
