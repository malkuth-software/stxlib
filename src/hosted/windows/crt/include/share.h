/* share.h for {x86_64,aarch64}-pc-windows-msvc: the sharing modes _sopen,
 * _sopen_s, _wsopen, _wsopen_s, _fsopen and _wfsopen take (Learn, "_sopen,
 * _wsopen", the shflag table).
 */
#ifndef STXLIB_CRT_SHARE_H
#define STXLIB_CRT_SHARE_H

#define _SH_DENYRW 0x10
#define _SH_DENYWR 0x20
#define _SH_DENYRD 0x30
#define _SH_DENYNO 0x40
#define _SH_SECURE 0x80

#define SH_DENYRW _SH_DENYRW
#define SH_DENYWR _SH_DENYWR
#define SH_DENYRD _SH_DENYRD
#define SH_DENYNO _SH_DENYNO

#endif /* STXLIB_CRT_SHARE_H */
