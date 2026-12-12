#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include "iomsg.h"                  /* struct dirent */

typedef struct _dir DIR;

DIR           *opendir(const char *path);
struct dirent *readdir(DIR *dir);       /* NULL at the end */
int            closedir(DIR *dir);
#include <sys/stat.h>                   /* S_ISDIR and friends, for d_mode */
#ifdef __cplusplus
}
#endif
