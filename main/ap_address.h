#pragma once
// Check the local endpoint only. No client-controlled Host or proxy headers.
static bool logger_ap_endpoint(const struct sockaddr_storage *addr, socklen_t length)
{
    if (length > sizeof(*addr)) return false;
    const uint32_t ap = inet_addr("192.168.4.1");
    if (addr->ss_family == AF_INET && length >= sizeof(struct sockaddr_in)) {
        struct sockaddr_in v4;
        memcpy(&v4, addr, sizeof(v4));
        return v4.sin_addr.s_addr == ap;
    }
#if CONFIG_LWIP_IPV6
    if (addr->ss_family == AF_INET6 && length >= sizeof(struct sockaddr_in6)) {
        struct sockaddr_in6 v6;
        memcpy(&v6, addr, sizeof(v6));
        static const unsigned char prefix[12] = {0,0,0,0,0,0,0,0,0,0,255,255};
        const unsigned char *bytes = (const unsigned char *)&v6.sin6_addr;
        return memcmp(bytes, prefix, sizeof(prefix)) == 0 &&
               memcmp(bytes + sizeof(prefix), &ap, sizeof(ap)) == 0;
    }
#endif
    return false;
}
static bool ap_socket(int fd)
{
    struct sockaddr_storage addr = {0};
    socklen_t length = sizeof(addr);
    return getsockname(fd, (struct sockaddr *)&addr, &length) == 0 &&
           logger_ap_endpoint(&addr, length);
}
