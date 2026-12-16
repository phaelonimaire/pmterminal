/* Put a "PM Terminal" object on the desktop, so testing is a double-click.
 * Run once from the install directory:  rexx mkobject.cmd
 * PROGTYPE=PM matters -- os2term is a Presentation Manager program, and a
 * VIO/WINDOWABLEVIO object would start it in the wrong session type.
 * Re-running is safe: SysCreateObject with "U" UPDATES the existing object
 * rather than making a second one. */
call RxFuncAdd "SysLoadFuncs", "RexxUtil", "SysLoadFuncs"
call SysLoadFuncs
parse source . . me
dir = filespec("drive", me) || filespec("path", me)

rc = SysCreateObject("WPProgram", "PM Terminal", "<WP_DESKTOP>",,
                     "EXENAME=" || dir || "runterm.cmd;OBJECTID=<PMTERMINAL>;PROGTYPE=PM;", "U")
if rc = 1 then
   say "desktop object 'PM Terminal' created/updated"
else
   say "SysCreateObject FAILED (rc=" || rc || ")"
