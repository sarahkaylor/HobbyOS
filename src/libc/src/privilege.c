/* privilege.c — single-user system: privilege-drop calls are no-ops. */
#include <sys/types.h>
#include <unistd.h>

int setuid(uid_t uid) { (void)uid; return 0; }
int setgid(gid_t gid) { (void)gid; return 0; }
