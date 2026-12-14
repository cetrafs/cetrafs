/* SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-cetrafs-Proprietary */
/*
 * The volume label (cetrafs_superblock_t.label): what a label may be,
 * and how one is read out of a superblock. Shared by mkfs.cetra -L,
 * label.cetra and cetrafs_id.
 */
#ifndef CETRAFS_FSLABEL_H
#define CETRAFS_FSLABEL_H

#include <stddef.h>
#include <string.h>

#include "cetrafs.h"

/*
 * Bytes in a UTF-8 sequence starting at s[0] (at most 'left' bytes
 * available), or 0 when it is not a valid one: overlong forms,
 * surrogates and code points past U+10FFFF are refused.
 */
static inline size_t cetrafs_utf8_seq(const unsigned char *s, size_t left)
{
    unsigned c = s[0], cp, min;
    size_t n, i;

    if (c < 0x80)
        return 1;
    if (c >= 0xc2 && c <= 0xdf)
        n = 2, cp = c & 0x1f, min = 0x80;
    else if (c >= 0xe0 && c <= 0xef)
        n = 3, cp = c & 0x0f, min = 0x800;
    else if (c >= 0xf0 && c <= 0xf4)
        n = 4, cp = c & 0x07, min = 0x10000;
    else
        return 0;
    if (n > left)
        return 0;
    for (i = 1; i < n; i++) {
        if ((s[i] & 0xc0) != 0x80)
            return 0;
        cp = (cp << 6) | (s[i] & 0x3f);
    }
    if (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
        return 0;
    return n;
}

/*
 * NULL when 'label' (len bytes) may be stored as a volume label, else
 * why not. Empty is allowed: it clears the label.
 */
static inline const char *cetrafs_fs_label_invalid(const char *label, size_t len)
{
    const unsigned char *s = (const unsigned char *) label;
    size_t i = 0, n;

    if (len > CETRAFS_FS_LABEL_LEN)
        return "is longer than 32 bytes";
    while (i < len) {
        if (s[i] < 0x20 || s[i] == 0x7f)
            return "holds a control character";
        n = cetrafs_utf8_seq(s + i, len - i);
        if (!n)
            return "is not valid UTF-8";
        i += n;
    }
    return NULL;
}

/* The label in 'sb' as a C string ('out' holds CETRAFS_FS_LABEL_LEN + 1). */
static inline void cetrafs_fs_label_get(const cetrafs_superblock_t *sb, char *out)
{
    size_t n = strnlen((const char *) sb->label, CETRAFS_FS_LABEL_LEN);

    memcpy(out, sb->label, n);
    out[n] = '\0';
}

/* Store 'label' (already accepted by cetrafs_fs_label_invalid()). */
static inline void cetrafs_fs_label_set(cetrafs_superblock_t *sb, const char *label)
{
    memset(sb->label, 0, sizeof(sb->label));
    memcpy(sb->label, label, strlen(label));
}

/* The volume UUID in its usual text form ('out' holds 37 bytes). */
static inline void cetrafs_uuid_str(const unsigned char *u, char *out)
{
    static const char hex[] = "0123456789abcdef";
    int i, o = 0;

    for (i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            out[o++] = '-';
        out[o++] = hex[u[i] >> 4];
        out[o++] = hex[u[i] & 15];
    }
    out[o] = '\0';
}

#endif
