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
/* Turns a display name into a hostname: lowercase letters and digits, any
 * other run of characters becomes one hyphen, apostrophes vanish ("Enrie's
 * office echo" -> "enries-office-echo"); at most size-1 (and 63) bytes, no
 * leading or trailing hyphen. Returns -1 when nothing is left. */
static inline int le_hostname_slug(const char *in, char *out, size_t size)
{
    size_t n = 0, cap = size ? size - 1 : 0;
    int gap = 0;
    if (!in || !out || !size)
        return -1;
    if (cap > 63)
        cap = 63;
    for (; *in && n < cap; in++) {
        unsigned char ch = (unsigned char)*in;
        if (ch == '\'')
            continue;
        if (ch == 0xe2 && (unsigned char)in[1] == 0x80 &&
            ((unsigned char)in[2] == 0x98 || (unsigned char)in[2] == 0x99)) {
            in += 2; /* a typographic apostrophe (U+2018/U+2019) */
            continue;
        }
        if (ch < 0x80 && isalnum(ch)) {
            if (gap && n) {
                out[n++] = '-';
                if (n >= cap)
                    break;
            }
            gap = 0;
            out[n++] = (char)tolower(ch);
        } else {
            gap = 1;
        }
    }
    while (n && out[n - 1] == '-')
        n--;
    out[n] = '\0';
    return n ? 0 : -1;
}
#endif
