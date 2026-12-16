/* Resource IDs shared by os2term.rc and os2term.c (SPEC Tier-2 #8 prefs notebook).
 * Plain integer #defines only -- os2term.rc is compiled by wrc without <os2.h>. */
#ifndef PREFRES_H
#define PREFRES_H

#define IDD_PREFS          9000   /* the notebook container dialog          */
#define IDD_PAGE_COLORS    9010   /* Colours page dialog                    */
#define IDD_PAGE_BEHAVIOR  9020   /* Behaviour page dialog                  */

#define IDC_NOTEBOOK       9001   /* the WC_NOTEBOOK control in IDD_PREFS    */

/* Colours page */
#define IDC_SCHEME_MSDOS   9011
#define IDC_SCHEME_TANGO   9012
#define IDC_SCHEME_XTERM   9013
#define IDC_COLORLIST      9014   /* listbox of the 16 palette slots        */
#define IDC_RED            9015
#define IDC_GREEN          9016
#define IDC_BLUE           9017
#define IDC_SETCOLOR       9018   /* "Set" -> write R/G/B into the slot      */
#define IDC_SWATCH         9019   /* preview static                         */
#define IDC_BOLDBRIGHT     9029

/* Behaviour page */
#define IDC_COPYSEL        9021
#define IDC_MENUBAR        9022
#define IDC_BELL           9023
#define IDC_SCROLLBACK     9024
#define IDC_FONTBTN        9025

/* Set Title (Terminal menu). A one-field dialog: the window title is normally
 * driven by OSC 0/2 from the running program (SPEC Tier-1 #5), and this lets the
 * user pin their own. */
#define IDD_SETTITLE       9030
#define IDC_TITLE          9031

/* Create ~/.bashrc (#85). The content is shown in an MLE and is EDITABLE before
 * anything is written: what lands on disk is what the user approved. Never
 * overwrites an existing file. */
/* Shell page (#86). The shell and the startup file belong together: the rc file
 * we offer to write is only meaningful for the shell that will actually run. */
#define IDD_PAGE_SHELL     9050
#define IDC_SHUSER         9051   /* static: $USER, the passwd lookup key      */
#define IDC_SHRESOLVED     9052   /* static: the shell in force and its source */
#define IDC_SHPATH         9053   /* entry:  an explicit override              */
#define IDC_SHUSEBASH      9054   /* button: fill the field with bash          */
#define IDC_SHMKRC         9055   /* button: open the Create startup file dlg  */
#define IDC_SHRCNOTE       9056   /* static: whether an rc file would be read  */

#define IDD_MKRC           9040
#define IDC_RCPATH         9041   /* static: the exact path to be written     */
#define IDC_RCTEXT         9042   /* MLE: the content, editable               */
#define IDC_RCNEVER        9043   /* checkbox: stop offering                  */

#endif
