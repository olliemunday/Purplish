// Stand-in: unified logging does not exist off Apple.
#pragma once
typedef void* os_log_t;
#define OS_LOG_DEFAULT ((os_log_t)0)
#define os_log(log, ...) ((void)(log))
