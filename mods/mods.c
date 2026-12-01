/*
 * mods/mods.c - the optional mods' switches. Every mod is off unless DotR-PC.ini has "mod_<name>=1" (runtime/dotr_main.c
 * puts such lines into the environment as DOTR_MOD_<NAME>, which can also be set directly). Asked once per mod.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mods.h"

void hw_log(int level, const char *fmt, ...);

int mod_on(const char *name)
{
    static struct { char name[32]; int on; } seen[16];
    static int nseen;
    char var[48] = "DOTR_MOD_";
    const char *v;
    int i, n = 9;
    for (i = 0; i < nseen; i++) if (!strcmp(seen[i].name, name)) return seen[i].on;
    for (i = 0; name[i] && n < (int)sizeof var - 1; i++) var[n++] = (char)toupper((unsigned char)name[i]);
    var[n] = 0;
    v = getenv(var);
    i = v && v[0] && strcmp(v, "0") && strcmp(v, "off");
    if (nseen < 16) { snprintf(seen[nseen].name, sizeof seen[nseen].name, "%s", name); seen[nseen++].on = i; }
    if (i) hw_log(2, "mods: %s on", name);
    return i;
}
