// Hooks that NativeUfs calls and SM-T733's other drivers provide. zijin has none of those drivers yet.
extern "C" __attribute__((weak)) int native_ram_block_shutdown (void) { return 1; }
extern "C" __attribute__((weak)) int native_boot_log_shutdown (void) { return 1; }
extern "C" __attribute__((weak)) void native_zone_dump_expanders (unsigned) {}
