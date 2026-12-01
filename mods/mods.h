/* mods/mods.h - the optional mods' switches (mods/README.md) */
#ifndef DOTR_MODS_H
#define DOTR_MODS_H
/* 1 when mod <name> is turned on: DotR-PC.ini "mod_<name>=1" (or the environment variable DOTR_MOD_<NAME>=1) */
int mod_on(const char *name);
#endif
