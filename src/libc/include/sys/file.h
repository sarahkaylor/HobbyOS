/*
 * sys/file.h — BSD flock() interface.
 *
 * HobbyOS has no advisory-lock layer; flock() is accepted and returns
 * success so single-process media tools (VLC's keystore) proceed.  This is
 * documented as a no-op, not a silent lie: cross-process locking is not
 * supported by the VFS today.
 */
#ifndef HOBBYOS_SYS_FILE_H
#define HOBBYOS_SYS_FILE_H

#ifdef __cplusplus
extern "C" {
#endif

#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8

int flock(int fd, int operation);

#ifdef __cplusplus
}
#endif

#endif /* HOBBYOS_SYS_FILE_H */
