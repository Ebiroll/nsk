/* glob(): see <glob.h>. */
#include <dirent.h>
#include <glob.h>
#include <stdlib.h>
#include <string.h>

static int match(const char *p, const char *s)
{
    for (; *p; p++, s++) {
        if (*p == '*') {
            for (p++; ; s++) {
                if (match(p, s))
                    return 1;
                if (!*s)
                    return 0;
            }
        }
        if (!*s || (*p != '?' && *p != *s))
            return 0;
    }
    return !*s;
}

int glob(const char *pattern, int flags, int (*errfunc)(const char *path, int err), glob_t *g)
{
    const char *slash = strrchr(pattern, '/'), *last = slash ? slash + 1 : pattern;
    size_t dirlen = (size_t)(last - pattern), room = 0;
    char dir[128];
    (void)flags; (void)errfunc;

    g->gl_pathc = 0;
    g->gl_pathv = 0;
    if (dirlen >= sizeof(dir))
        return GLOB_ABORTED;
    memcpy(dir, pattern, dirlen);
    dir[dirlen > 1 ? dirlen - 1 : dirlen] = 0;             /* without the last slash, but "/" stays */
    DIR *d = opendir(dirlen ? dir : ".");
    if (!d)
        return GLOB_ABORTED;
    for (struct dirent *e; (e = readdir(d)); ) {
        if (!match(last, e->d_name) || (e->d_name[0] == '.' && last[0] != '.'))
            continue;
        if (g->gl_pathc + 2 > room) {
            char **v = realloc(g->gl_pathv, (room += 16) * sizeof(*v));
            if (!v)
                break;
            g->gl_pathv = v;
        }
        char *path = malloc(dirlen + strlen(e->d_name) + 1);
        if (!path)
            break;
        memcpy(path, pattern, dirlen);
        strcpy(path + dirlen, e->d_name);
        size_t at = g->gl_pathc++;                          /* kept sorted */
        for (; at && strcmp(g->gl_pathv[at - 1], path) > 0; at--)
            g->gl_pathv[at] = g->gl_pathv[at - 1];
        g->gl_pathv[at] = path;
        g->gl_pathv[g->gl_pathc] = 0;
    }
    closedir(d);
    return g->gl_pathc ? 0 : GLOB_NOMATCH;
}

void globfree(glob_t *g)
{
    for (size_t i = 0; i < g->gl_pathc; i++)
        free(g->gl_pathv[i]);
    free(g->gl_pathv);
    g->gl_pathc = 0;
    g->gl_pathv = 0;
}
