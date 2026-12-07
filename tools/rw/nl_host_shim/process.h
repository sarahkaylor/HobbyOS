#ifndef NL_HOST_SHIM_PROCESS_H
#define NL_HOST_SHIM_PROCESS_H
struct process { int pid; };
struct process *process_group(struct process *p);
#endif
