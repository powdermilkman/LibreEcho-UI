#ifndef LIBREECHO_ESPHOME_NAME_H
#define LIBREECHO_ESPHOME_NAME_H
/* The default name of an Echo nobody has named: "libreecho-" plus the last
 * four hex digits of its Wi-Fi MAC (e.g. "libreecho-529b"). Shared by the web
 * daemon (kernel hostname, so libreecho-<xxxx>.local) and esphomed (ESPHome
 * node name), so both agree without either writing the config at boot. */
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

/* "libreecho" (any case), or nothing at all, is the old shared default. */
static inline int le_hostname_is_generic(const char *name)
{
    return !name || !name[0] || !strcmp(name, "(none)") ||
           !strcasecmp(name, "libreecho");
}

/* Letters, digits and hyphens, not starting with a hyphen (a hostname label). */
static inline int le_name_valid(const char *name)
{
    size_t i;
    if (!name || !name[0] || name[0] == '-')
        return 0;
    for (i = 0; name[i]; i++)
        if (!isalnum((unsigned char)name[i]) && name[i] != '-')
            return 0;
    return i <= 63;
}

/* mac: any text whose last four hex digits are the MAC's last two octets
 * (aa:bb:cc:dd:ee:ff, aabbccddeeff, AA-BB-...). Returns 0 and writes a valid
 * lowercase hostname, or -1 when the MAC has fewer than 12 hex digits or is
 * all zeros. */
static inline int le_default_hostname(const char *mac, char *out, size_t size)
{
    char hex[13];
    size_t n = 0, i;
    int nonzero = 0;
    if (!mac || !out || size < 15)
        return -1;
    for (i = 0; mac[i]; i++) {
        if (!isxdigit((unsigned char)mac[i]))
            continue;
        if (n >= 12)
            return -1;
        hex[n++] = (char)tolower((unsigned char)mac[i]);
        if (mac[i] != '0')
            nonzero = 1;
    }
    if (n != 12 || !nonzero)
        return -1;
    return snprintf(out, size, "libreecho-%.4s", hex + 8) == 14 ? 0 : -1;
}
#endif
