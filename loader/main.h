#ifndef __MAIN_H__
#define __MAIN_H__

#include <psp2/touch.h>
#include "config.h"
#include "so_util.h"

extern so_module mcpe_mod;

int  ret0(void);
int  ret1(void);

int  debugPrintf(char *text, ...);

SceUID _vshKernelSearchModuleByName(const char *name, const void *param);

#endif
