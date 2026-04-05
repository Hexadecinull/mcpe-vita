#ifndef __CONFIG_H__
#define __CONFIG_H__

#define LOAD_ADDRESS 0x98000000

// MCPE 0.10.5 is ~15MB .so but expands significantly; give it plenty of heap
#define MEMORY_NEWLIB_MB 256
#define MEMORY_VITAGL_THRESHOLD_MB 8

#define SCREEN_W 960
#define SCREEN_H 544

// Data root on the memory card
#define DATA_PATH "ux0:data/minecraftpe"

#endif
