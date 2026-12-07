#ifndef NL_HOST_SHIM_UNIX_H
#define NL_HOST_SHIM_UNIX_H
struct usock { int id; };
int usock_send(struct usock *u, int end, const void *buf, int len, int nonblock);
#endif
