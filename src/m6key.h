/* m6key.h -- the on-the-wire key record for Backend B input.
 *
 * The PM front-end (os2termb) decodes a WM_CHAR into this compact record and
 * writes it to \PIPE\M6KBD; the VIO-session helper (viotest) reads it, builds an
 * OS/2 KBD monitor keystroke packet, and DosMonWrites it so the hosted CMD.EXE's
 * KbdCharIn sees a real keystroke. Decoding of PM KC_* flags happens on the PM
 * side (which has pmwin.h); the helper stays free of PM headers.
 *
 * Canonical definition -- included by BOTH os2termb.c (gcc/kLIBC) and viotest.c
 * (OpenWatcom). One struct, two toolchains: each side _Static_asserts its size.
 */
#ifndef M6KEY_H
#define M6KEY_H

#define M6KBD_PIPE  "\\PIPE\\M6KBD"

#pragma pack(1)
typedef struct m6_keyrec {
    unsigned char chChar;   /* PM char code (shift/caps/codepage already applied); 0 if none */
    unsigned char pmScan;   /* PM hardware scancode (CHAR4FROMMP(mp1)) -> VIO scan via table   */
    unsigned char flags;    /* KF_* below                                                     */
    unsigned char pad;      /* keep the record 4 bytes / naturally aligned                    */
} KEYREC;
#pragma pack()

#define KF_KEYUP  0x01
#define KF_CTRL   0x02
#define KF_ALT    0x04
#define KF_SHIFT  0x08

#endif /* M6KEY_H */
