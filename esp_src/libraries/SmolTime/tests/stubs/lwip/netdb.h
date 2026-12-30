#ifndef LWIP_NETDB_H_STUB
#define LWIP_NETDB_H_STUB
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
int lwip_getaddrinfo(const char *name, const char *service, const struct addrinfo *hints,
                     struct addrinfo **result);
void lwip_freeaddrinfo(struct addrinfo *info);
#endif
