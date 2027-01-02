/* Included before every file of this directory: the numbers of `wifi NAME=VALUE ...` (USB log port) before the boot arguments. */
#pragma once
#include <pexpert/pexpert.h>
boolean_t zijin_wifi_argn(const char *name, void *value, int size);
boolean_t zijin_wifi_args(const char *name, char *value, int size);
#define PE_parse_boot_argn      zijin_wifi_argn
#define PE_parse_boot_arg_str   zijin_wifi_args
