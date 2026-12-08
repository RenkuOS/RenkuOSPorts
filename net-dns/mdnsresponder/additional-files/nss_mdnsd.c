/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	"mdnsd" source for the hosts database of the system resolver, which uses
	NetBSD's nsswitch: getaddrinfo() of a name in .local asks mdnsd, through
	DNSServiceGetAddrInfo(). Other names are left to the next source.
	Enable it in settings/network/nsswitch.conf:

		hosts: files mdnsd [NOTFOUND=return] dns

	A name in .local that mdnsd doesn't find is "not found", so that it isn't
	sent to the DNS server too (RFC 6762, section 3), which can take a long
	time to answer. For every other name the source is "unavailable".
*/


#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>

#include <dns_sd.h>


// From the resolver's nsswitch.h, which isn't a public header.
#define NS_SUCCESS	(1 << 0)
#define NS_UNAVAIL	(1 << 1)
#define NS_NOTFOUND	(1 << 2)

typedef int (*nss_method)(void*, void*, va_list);

typedef struct {
	const char*	database;
	const char*	name;
	nss_method	method;
	void*		mdata;
} ns_mtab;

typedef void (*nss_module_unregister_fn)(ns_mtab*, unsigned int);


// mdnsd answers from its cache at once, a query on the network takes up to a
// second or so.
static const int kTimeout = 3000;
	// in ms, for the first answer
static const int kMoreTimeout = 200;
	// in ms, for further addresses after an answer


struct lookup {
	const struct addrinfo*	hints;
	struct addrinfo*		first;
	struct addrinfo**		last;
	int						error;
};


static int
is_local_name(const char* name)
{
	size_t length = strlen(name);

	if (length > 0 && name[length - 1] == '.')
		length--;
	if (length < 6)
		return 0;
	return strncasecmp(name + length - 6, ".local", 6) == 0;
}


static int
now_ms(void)
{
	struct timespec time;
	clock_gettime(CLOCK_MONOTONIC, &time);
	return (int)(time.tv_sec * 1000 + time.tv_nsec / 1000000);
}


static void DNSSD_API
address_reply(DNSServiceRef ref, DNSServiceFlags flags, uint32_t interface,
	DNSServiceErrorType error, const char* name,
	const struct sockaddr* address, uint32_t ttl, void* context)
{
	struct lookup* lookup = (struct lookup*)context;
	struct addrinfo* info;
	socklen_t length;

	(void)ref;
	(void)interface;
	(void)name;
	(void)ttl;

	if (error != kDNSServiceErr_NoError) {
		lookup->error = error;
		return;
	}
	if ((flags & kDNSServiceFlagsAdd) == 0 || address == NULL)
		return;

	if (address->sa_family == AF_INET)
		length = sizeof(struct sockaddr_in);
	else if (address->sa_family == AF_INET6)
		length = sizeof(struct sockaddr_in6);
	else
		return;

	if (lookup->hints->ai_family != AF_UNSPEC
		&& lookup->hints->ai_family != address->sa_family) {
		return;
	}

	// The resolver frees the list with freeaddrinfo(), which frees each
	// entry, but not its address: allocate both in one block, as the
	// resolver does.
	info = calloc(1, sizeof(struct addrinfo) + length);
	if (info == NULL) {
		lookup->error = kDNSServiceErr_NoMemory;
		return;
	}

	*info = *lookup->hints;
	info->ai_family = address->sa_family;
	info->ai_addrlen = length;
	info->ai_addr = (struct sockaddr*)(info + 1);
	info->ai_canonname = NULL;
	info->ai_next = NULL;
	memcpy(info->ai_addr, address, length);
	info->ai_addr->sa_len = length;
	if (address->sa_family == AF_INET)
		((struct sockaddr_in*)info->ai_addr)->sin_port = 0;
	else
		((struct sockaddr_in6*)info->ai_addr)->sin6_port = 0;

	*lookup->last = info;
	lookup->last = &info->ai_next;
}


static int
mdnsd_getaddrinfo(void* result, void* data, va_list args)
{
	const char* name = va_arg(args, const char*);
	const struct addrinfo* hints = va_arg(args, const struct addrinfo*);
	struct lookup lookup;
	DNSServiceProtocol protocols = 0;
	DNSServiceRef ref;
	struct pollfd pollInfo;
	int deadline;

	(void)data;

	if (name == NULL || hints == NULL || !is_local_name(name))
		return NS_UNAVAIL;

	if (hints->ai_family == AF_INET)
		protocols = kDNSServiceProtocol_IPv4;
	else if (hints->ai_family == AF_INET6)
		protocols = kDNSServiceProtocol_IPv6;
	else if (hints->ai_family != AF_UNSPEC)
		return NS_UNAVAIL;

	lookup.hints = hints;
	lookup.first = NULL;
	lookup.last = &lookup.first;
	lookup.error = kDNSServiceErr_NoError;

	if (DNSServiceGetAddrInfo(&ref, 0, 0, protocols, name, address_reply,
			&lookup) != kDNSServiceErr_NoError) {
		// mdnsd isn't running
		return NS_UNAVAIL;
	}

	pollInfo.fd = DNSServiceRefSockFD(ref);
	pollInfo.events = POLLIN;
	deadline = now_ms() + kTimeout;
	for (;;) {
		int wait = deadline - now_ms();
		int status;
		if (wait <= 0)
			break;

		status = poll(&pollInfo, 1, wait);
		if (status < 0 && errno == EINTR)
			continue;
		if (status <= 0)
			break;
		if (DNSServiceProcessResult(ref) != kDNSServiceErr_NoError
			|| lookup.error != kDNSServiceErr_NoError) {
			break;
		}

		// once there is an address, wait a little for the other family
		if (lookup.first != NULL && deadline - now_ms() > kMoreTimeout)
			deadline = now_ms() + kMoreTimeout;
	}
	DNSServiceRefDeallocate(ref);

	if (lookup.first == NULL)
		return NS_NOTFOUND;

	*(struct addrinfo**)result = lookup.first;
	return NS_SUCCESS;
}


static ns_mtab sMethods[] = {
	{ "hosts", "getaddrinfo", mdnsd_getaddrinfo, NULL },
};


ns_mtab*
nss_module_register(const char* source, unsigned int* count,
	nss_module_unregister_fn* unregister)
{
	(void)source;

	*count = sizeof(sMethods) / sizeof(sMethods[0]);
	*unregister = NULL;
	return sMethods;
}
