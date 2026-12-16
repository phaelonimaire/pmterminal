/* cp850.h -- CP850 (the OS/2 default code page here) high half -> Unicode.
 *
 * WHY THIS EXISTS. A hosted VIO program writes CELL BYTES in the session's code
 * page; libvterm speaks Unicode. Without a mapping, libvterm's non-UTF-8 path
 * treats a byte >= 0x80 as GR and strips the high bit outright --
 * encoding.c:decode_usascii does `c = bytes[*pos] ^ is_gr` -- so tedit's
 * 0xCD box-drawing rule rendered as 0x4D, the letter 'M' (tracker #50).
 *
 * PROVENANCE: generated from Python's `cp850` codec, which implements the
 * Unicode Consortium's CP850.TXT mapping. Regenerate with:
 *     python3 -c "print([hex(ord(bytes([b]).decode('cp850'))) for b in range(0x80,0x100)])"
 * Index with (byte - 0x80); bytes below 0x80 are ASCII and need no table.
 *
 * NOT the whole story: the session's code page is queryable (VioGetCp) and a
 * program may change it. This table is the common case, not a substitute for
 * asking -- see #50 for that follow-up.
 */
#ifndef CP850_H
#define CP850_H

static const unsigned short cp850_to_ucs[128] = {
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7,  /* 80-87 ........ */
    0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,  /* 88-8F ........ */
    0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9,  /* 90-97 ........ */
    0x00FF, 0x00D6, 0x00DC, 0x00F8, 0x00A3, 0x00D8, 0x00D7, 0x0192,  /* 98-9F ........ */
    0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA,  /* A0-A7 ........ */
    0x00BF, 0x00AE, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,  /* A8-AF ........ */
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x00C1, 0x00C2, 0x00C0,  /* B0-B7 ........ */
    0x00A9, 0x2563, 0x2551, 0x2557, 0x255D, 0x00A2, 0x00A5, 0x2510,  /* B8-BF ........ */
    0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x00E3, 0x00C3,  /* C0-C7 ........ */
    0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x00A4,  /* C8-CF ........ */
    0x00F0, 0x00D0, 0x00CA, 0x00CB, 0x00C8, 0x0131, 0x00CD, 0x00CE,  /* D0-D7 ........ */
    0x00CF, 0x2518, 0x250C, 0x2588, 0x2584, 0x00A6, 0x00CC, 0x2580,  /* D8-DF ........ */
    0x00D3, 0x00DF, 0x00D4, 0x00D2, 0x00F5, 0x00D5, 0x00B5, 0x00FE,  /* E0-E7 ........ */
    0x00DE, 0x00DA, 0x00DB, 0x00D9, 0x00FD, 0x00DD, 0x00AF, 0x00B4,  /* E8-EF ........ */
    0x00AD, 0x00B1, 0x2017, 0x00BE, 0x00B6, 0x00A7, 0x00F7, 0x00B8,  /* F0-F7 ........ */
    0x00B0, 0x00A8, 0x00B7, 0x00B9, 0x00B3, 0x00B2, 0x25A0, 0x00A0,  /* F8-FF ........ */
};

/* Exact inverse: Unicode -> CP850 byte, or 0 if this code page has no such
 * character. Linear over 128 entries, and only ever called for a NON-ASCII cell,
 * so it costs nothing on ordinary text.
 *
 * It matters for more than box drawing. The renderer used to take any codepoint
 * below 256 as a byte to draw, which silently assumes Latin-1 -- but the
 * presentation space draws CP850, where 0xE9 is 'U-acute', not 'e-acute'. So
 * every accented character rendered as a different accented character. */
static unsigned char cp850_from_ucs(unsigned long ucs)
{
    int i;
    if (ucs < 0x80) return (unsigned char)ucs;
    for (i = 0; i < 128; i++)
        if (cp850_to_ucs[i] == (unsigned short)ucs)
            return (unsigned char)(0x80 + i);
    return 0;
}

#endif /* CP850_H */
