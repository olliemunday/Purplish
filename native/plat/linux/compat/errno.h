// Wraps the host <errno.h> and adds the Darwin names it lacks. Their values are private:
// 1000 + the Darwin number, so plat::darwin_errno() (plat/errno_map.h) can undo them and no host
// call ever returns one. Inside the core errno values are HOST values until kern/kernel.cpp.
// ENOTSUP is redefined too (Linux has ENOTSUP == EOPNOTSUPP, Darwin does not): core code saying
// ENOTSUP means Darwin 45, EOPNOTSUPP (host 95) means Darwin 102. A host call never returns this
// ENOTSUP, so test host failures with EOPNOTSUPP.
#pragma once
#include_next <errno.h>

#define EPROCLIM 1067
#define EBADRPC 1072
#define ERPCMISMATCH 1073
#define EPROGUNAVAIL 1074
#define EPROGMISMATCH 1075
#define EPROCUNAVAIL 1076
#define EFTYPE 1079
#define EAUTH 1080
#define ENEEDAUTH 1081
#define EPWROFF 1082
#define EDEVERR 1083
#define EBADEXEC 1085
#define EBADARCH 1086
#define ESHLIBVERS 1087
#define EBADMACHO 1088
#define ENOATTR 1093
#define ENOPOLICY 1103
#define EQFULL 1106
#undef ENOTSUP
#define ENOTSUP 1045
