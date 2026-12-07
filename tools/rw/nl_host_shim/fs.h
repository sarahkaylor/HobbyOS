#ifndef NL_HOST_SHIM_FS_H
#define NL_HOST_SHIM_FS_H
struct process;
int file_close(struct process *p, int fd);
#endif
