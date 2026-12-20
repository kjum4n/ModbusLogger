#include <stdbool.h>
#include <assert.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <stdio.h>
#include <string.h>
#include "../main/ap_address.h"
int main(void){
    struct sockaddr_storage local = {0};
    struct sockaddr_in v4 = {.sin_family=AF_INET};
    v4.sin_addr.s_addr=inet_addr("192.168.4.1");
    memcpy(&local,&v4,sizeof(v4));
    assert(logger_ap_endpoint(&local,sizeof(v4)));
    assert(!logger_ap_endpoint(&local,sizeof(v4)-1));
    v4.sin_addr.s_addr=inet_addr("192.168.1.20");
    memcpy(&local,&v4,sizeof(v4));
    assert(!logger_ap_endpoint(&local,sizeof(v4)));
    struct sockaddr_in6 v6 = {.sin6_family=AF_INET6};
    const char *ips[]={"::ffff:192.168.4.1","::ffff:192.168.1.20","::192.168.4.1","::1","fe80::1","::"};
    for(unsigned i=0;i<sizeof(ips)/sizeof(*ips);i++){
        assert(inet_pton(AF_INET6,ips[i],&v6.sin6_addr)==1);
        memcpy(&local,&v6,sizeof(v6));
        assert(logger_ap_endpoint(&local,sizeof(v6))==(i==0 && CONFIG_LWIP_IPV6));
        assert(!logger_ap_endpoint(&local,sizeof(v4)));
    }
    assert(!ap_socket(-1));
    puts("PASS: AP endpoint, mapped addresses, STA rejection, invalid descriptor");
}
