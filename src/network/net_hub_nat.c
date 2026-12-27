/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Pure-C NAT traversal (NAT-PMP, UPnP-IGD, RFC 5389 STUN) and
 *          unified Relay transport client (UDP, RFC 6455 WS, and native
 *          OS TLS WSS via WinHTTP on Windows / dlopen libssl on POSIX).
 *          Zero external link dependencies.
 */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#    define WIN32_LEAN_AND_MEAN
#    include <winsock2.h>
#    include <ws2tcpip.h>
#    include <windows.h>
#    include <iphlpapi.h>
#    include <winhttp.h>
typedef SOCKET nat_sock_t;
#    define NAT_INVALID_SOCK INVALID_SOCKET
#    define nat_close_sock(s) closesocket(s)
#else
#    include <dlfcn.h>
#    include <errno.h>
#    include <fcntl.h>
#    include <ifaddrs.h>
#    include <netdb.h>
#    include <poll.h>
#    include <pthread.h>
#    include <time.h>
#    include <unistd.h>
#    include <arpa/inet.h>
#    include <net/if.h>
#    include <netinet/in.h>
#    include <netinet/tcp.h>
#    include <sys/socket.h>
typedef int nat_sock_t;
#    define NAT_INVALID_SOCK (-1)
#    define nat_close_sock(s) close(s)
#endif

#include <86box/net_hub.h>

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */
static inline uint16_t
nat_rd16_be(const uint8_t *p)
{
    return (uint16_t) (((uint16_t) p[0] << 8) | (uint16_t) p[1]);
}

static inline void
nat_wr16_be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t) (v >> 8);
    p[1] = (uint8_t) (v & 0xffu);
}

static inline uint32_t
nat_rd32_be(const uint8_t *p)
{
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16)
        | ((uint32_t) p[2] << 8) | (uint32_t) p[3];
}

static inline void
nat_wr32_be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t) (v >> 24);
    p[1] = (uint8_t) ((v >> 16) & 0xffu);
    p[2] = (uint8_t) ((v >> 8) & 0xffu);
    p[3] = (uint8_t) (v & 0xffu);
}

static void
nat_fmt_ip(uint32_t ip_host, char *out, size_t out_sz)
{
    snprintf(out, out_sz, "%u.%u.%u.%u",
             (unsigned) ((ip_host >> 24) & 0xffu),
             (unsigned) ((ip_host >> 16) & 0xffu),
             (unsigned) ((ip_host >> 8) & 0xffu),
             (unsigned) (ip_host & 0xffu));
}

static int
nat_wait_readable(nat_sock_t s, int timeout_ms)
{
#ifdef _WIN32
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(s, &rfds);
    struct timeval tv;
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    return select(0, &rfds, NULL, NULL, &tv);
#else
    struct pollfd pfd;
    pfd.fd      = s;
    pfd.events  = POLLIN;
    pfd.revents = 0;
    return poll(&pfd, 1, timeout_ms);
#endif
}

static int
nat_set_nonblock(nat_sock_t s, int nb)
{
#ifdef _WIN32
    u_long mode = nb ? 1UL : 0UL;
    return ioctlsocket(s, FIONBIO, &mode) == 0;
#else
    int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0)
        return 0;
    if (nb)
        flags |= O_NONBLOCK;
    else
        flags &= ~O_NONBLOCK;
    return fcntl(s, F_SETFL, flags) == 0;
#endif
}

static int
nat_resolve_ipv4(const char *host, uint16_t port, struct sockaddr_in *out)
{
    if (!host || host[0] == '\0' || !out)
        return 0;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned) port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res)
        return 0;
    memcpy(out, res->ai_addr, sizeof(struct sockaddr_in));
    freeaddrinfo(res);
    return 1;
}

static nat_sock_t
nat_tcp_connect_timeout(const char *host, uint16_t port, int timeout_ms)
{
    struct sockaddr_in sa;
    if (!nat_resolve_ipv4(host, port, &sa))
        return NAT_INVALID_SOCK;

    nat_sock_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == NAT_INVALID_SOCK)
        return NAT_INVALID_SOCK;

    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *) &one, sizeof(one));
    nat_set_nonblock(s, 1);

    int rc = connect(s, (struct sockaddr *) &sa, (socklen_t) sizeof(sa));
    if (rc != 0) {
#ifdef _WIN32
        int err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS) {
            nat_close_sock(s);
            return NAT_INVALID_SOCK;
        }
        fd_set wfds, efds;
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        FD_SET(s, &wfds);
        FD_SET(s, &efds);
        struct timeval tv;
        tv.tv_sec  = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        int sr = select(0, NULL, &wfds, &efds, &tv);
        if (sr <= 0 || FD_ISSET(s, &efds) || !FD_ISSET(s, &wfds)) {
            nat_close_sock(s);
            return NAT_INVALID_SOCK;
        }
#else
        if (errno != EINPROGRESS) {
            nat_close_sock(s);
            return NAT_INVALID_SOCK;
        }
        struct pollfd pfd;
        pfd.fd      = s;
        pfd.events  = POLLOUT;
        pfd.revents = 0;
        if (poll(&pfd, 1, timeout_ms) <= 0) {
            nat_close_sock(s);
            return NAT_INVALID_SOCK;
        }
        int       soerr = 0;
        socklen_t slen  = sizeof(soerr);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, &soerr, &slen) != 0 || soerr != 0) {
            nat_close_sock(s);
            return NAT_INVALID_SOCK;
        }
#endif
    }

    nat_set_nonblock(s, 0);
    return s;
}

static const char *
nat_strcasestr(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0])
        return hay;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower((unsigned char) p[i]) == tolower((unsigned char) needle[i]))
            i++;
        if (i == nlen)
            return p;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Local LAN IP & Default Gateway Detection                            */
/* ------------------------------------------------------------------ */
static void
detect_lan_and_gateway(uint32_t *out_lan, uint32_t *out_gw)
{
    uint32_t lan = 0u;
    uint32_t gw  = 0u;

#ifdef _WIN32
    ULONG            sz = 16384;
    IP_ADAPTER_INFO *ai = (IP_ADAPTER_INFO *) malloc(sz);
    if (ai && GetAdaptersInfo(ai, &sz) == ERROR_BUFFER_OVERFLOW) {
        free(ai);
        ai = (IP_ADAPTER_INFO *) malloc(sz);
    }
    if (ai && GetAdaptersInfo(ai, &sz) == NO_ERROR) {
        uint32_t fallback_lan = 0u;
        for (IP_ADAPTER_INFO *a = ai; a; a = a->Next) {
            const char *ip_s = a->IpAddressList.IpAddress.String;
            const char *gw_s = a->GatewayList.IpAddress.String;
            if (!ip_s || strcmp(ip_s, "0.0.0.0") == 0 || strncmp(ip_s, "127.", 4) == 0 || strncmp(ip_s, "169.254.", 8) == 0)
                continue;
            struct in_addr in;
            if (inet_pton(AF_INET, ip_s, &in) != 1)
                continue;
            uint32_t h = ntohl(in.s_addr);
            if ((h & 0xffc00000u) == 0x64400000u) /* Skip Tailscale 100.64/10 for LAN/gateway */
                continue;
            if (fallback_lan == 0u)
                fallback_lan = h;
            if (gw_s && strcmp(gw_s, "0.0.0.0") != 0) {
                struct in_addr gin;
                if (inet_pton(AF_INET, gw_s, &gin) == 1) {
                    lan = h;
                    gw  = ntohl(gin.s_addr);
                    break;
                }
            }
        }
        if (lan == 0u)
            lan = fallback_lan;
    }
    free(ai);
#else
    /* Parse /proc/net/route for default gateway on Linux */
    FILE *fp = fopen("/proc/net/route", "r");
    char  gw_iface[32] = "";
    if (fp) {
        char line[256];
        if (fgets(line, sizeof(line), fp)) {
            while (fgets(line, sizeof(line), fp)) {
                char     iface[32];
                unsigned dest = 0, gateway = 0, flags = 0;
                if (sscanf(line, "%31s %x %x %x", iface, &dest, &gateway, &flags) == 4) {
                    if (dest == 0u && (flags & 0x2u) && gateway != 0u) {
                        gw = ntohl(gateway);
                        snprintf(gw_iface, sizeof(gw_iface), "%s", iface);
                        break;
                    }
                }
            }
        }
        fclose(fp);
    }

    struct ifaddrs *ifs = NULL;
    if (getifaddrs(&ifs) == 0) {
        uint32_t fallback_lan = 0u;
        for (struct ifaddrs *ifp = ifs; ifp; ifp = ifp->ifa_next) {
            if (!ifp->ifa_addr || ifp->ifa_addr->sa_family != AF_INET || !(ifp->ifa_flags & IFF_UP))
                continue;
            const struct sockaddr_in *sin = (const struct sockaddr_in *) ifp->ifa_addr;
            uint32_t                  h   = ntohl(sin->sin_addr.s_addr);
            if ((h >> 24) == 127u || (h >> 16) == 0xa9feu || (h & 0xffc00000u) == 0x64400000u)
                continue;
            if (gw_iface[0] && ifp->ifa_name && strcmp(ifp->ifa_name, gw_iface) == 0) {
                lan = h;
                break;
            }
            if (fallback_lan == 0u)
                fallback_lan = h;
        }
        if (lan == 0u)
            lan = fallback_lan;
        freeifaddrs(ifs);
    }
#endif

    if (out_lan)
        *out_lan = lan;
    if (out_gw)
        *out_gw = gw;
}

uint32_t
net_hub_detect_lan_ip(void)
{
    uint32_t lan = 0u;
    detect_lan_and_gateway(&lan, NULL);
    return lan;
}

uint32_t
net_hub_detect_gateway_ip(void)
{
    uint32_t gw = 0u;
    detect_lan_and_gateway(NULL, &gw);
    return gw;
}

/* ------------------------------------------------------------------ */
/* NAT-PMP (RFC 6886) UDP Port Mapping                                 */
/* ------------------------------------------------------------------ */
static int
natpmp_request(uint32_t gw_ip, uint16_t local_port, uint16_t ext_port, uint32_t lifetime_sec,
               uint32_t *out_pub_ip, uint16_t *out_ext_port)
{
    if (gw_ip == 0u)
        return 0;

    nat_sock_t s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == NAT_INVALID_SOCK)
        return 0;

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family      = AF_INET;
    dst.sin_addr.s_addr = htonl(gw_ip);
    dst.sin_port        = htons(5351u);

    /* Step 1: Query public IP if requested */
    if (out_pub_ip) {
        uint8_t req_ip[2] = { 0u, 0u };
        sendto(s, (const char *) req_ip, (int) sizeof(req_ip), 0,
               (struct sockaddr *) &dst, (socklen_t) sizeof(dst));
        if (nat_wait_readable(s, 150) > 0) {
            uint8_t            resp[32];
            struct sockaddr_in from;
            socklen_t          flen = sizeof(from);
            int                n    = (int) recvfrom(s, (char *) resp, (int) sizeof(resp), 0,
                                                     (struct sockaddr *) &from, &flen);
            if (n >= 12 && resp[0] == 0u && resp[1] == 128u && nat_rd16_be(resp + 2) == 0u)
                *out_pub_ip = nat_rd32_be(resp + 8);
        }
    }

    /* Step 2: Map (or unmap if lifetime == 0) UDP port */
    uint8_t req[12];
    memset(req, 0, sizeof(req));
    req[0] = 0u; /* version 0 */
    req[1] = 1u; /* op 1 = UDP map */
    nat_wr16_be(req + 4, local_port);
    nat_wr16_be(req + 6, ext_port);
    nat_wr32_be(req + 8, lifetime_sec);

    int ok = 0;
    sendto(s, (const char *) req, (int) sizeof(req), 0,
           (struct sockaddr *) &dst, (socklen_t) sizeof(dst));
    if (nat_wait_readable(s, 200) > 0) {
        uint8_t            resp[32];
        struct sockaddr_in from;
        socklen_t          flen = sizeof(from);
        int                n    = (int) recvfrom(s, (char *) resp, (int) sizeof(resp), 0,
                                                 (struct sockaddr *) &from, &flen);
        if (n >= 16 && resp[0] == 0u && resp[1] == 129u && nat_rd16_be(resp + 2) == 0u) {
            if (out_ext_port)
                *out_ext_port = nat_rd16_be(resp + 10);
            ok = 1;
        }
    }

    nat_close_sock(s);
    return ok;
}

/* ------------------------------------------------------------------ */
/* UPnP-IGD (SSDP Discovery + SOAP AddPortMapping / DeletePortMapping) */
/* ------------------------------------------------------------------ */
static int
upnp_parse_http_url(const char *url, char *host_out, size_t host_sz,
                    uint16_t *port_out, char *path_out, size_t path_sz)
{
    if (!url)
        return 0;
    if (strncmp(url, "http://", 7) == 0)
        url += 7;
    else
        return 0;

    const char *slash = strchr(url, '/');
    const char *end   = slash ? slash : (url + strlen(url));
    const char *colon = NULL;
    for (const char *p = url; p < end; p++) {
        if (*p == ':') {
            colon = p;
            break;
        }
    }
    size_t hlen = (size_t) ((colon ? colon : end) - url);
    if (hlen == 0u || hlen >= host_sz)
        return 0;
    memcpy(host_out, url, hlen);
    host_out[hlen] = '\0';
    *port_out      = 80u;
    if (colon && colon + 1 < end) {
        int p = atoi(colon + 1);
        if (p > 0 && p <= 65535)
            *port_out = (uint16_t) p;
    }
    if (slash)
        snprintf(path_out, path_sz, "%s", slash);
    else
        snprintf(path_out, path_sz, "/");
    return 1;
}

static int
upnp_http_exchange(const char *host, uint16_t port, const char *req, size_t req_len,
                   char *resp, size_t resp_cap, int timeout_ms)
{
    nat_sock_t s = nat_tcp_connect_timeout(host, port, timeout_ms);
    if (s == NAT_INVALID_SOCK)
        return -1;

    size_t sent = 0;
    while (sent < req_len) {
        int n = (int) send(s, req + sent, (int) (req_len - sent), 0);
        if (n <= 0) {
            nat_close_sock(s);
            return -1;
        }
        sent += (size_t) n;
    }

    size_t got = 0;
    while (got + 1u < resp_cap) {
        if (nat_wait_readable(s, timeout_ms) <= 0)
            break;
        int n = (int) recv(s, resp + got, (int) (resp_cap - 1u - got), 0);
        if (n <= 0)
            break;
        got += (size_t) n;
    }
    resp[got] = '\0';
    nat_close_sock(s);
    return (int) got;
}

static int
upnp_extract_xml_tag(const char *xml, const char *tag, char *out, size_t out_sz)
{
    char open_tag[64];
    char close_tag[64];
    snprintf(open_tag, sizeof(open_tag), "<%s>", tag);
    snprintf(close_tag, sizeof(close_tag), "</%s>", tag);
    const char *a = nat_strcasestr(xml, open_tag);
    if (!a)
        return 0;
    a += strlen(open_tag);
    const char *b = nat_strcasestr(a, close_tag);
    if (!b || b <= a)
        return 0;
    while (a < b && (*a == ' ' || *a == '\t' || *a == '\r' || *a == '\n'))
        a++;
    while (b > a && (b[-1] == ' ' || b[-1] == '\t' || b[-1] == '\r' || b[-1] == '\n'))
        b--;
    size_t len = (size_t) (b - a);
    if (len >= out_sz)
        len = out_sz - 1u;
    memcpy(out, a, len);
    out[len] = '\0';
    return len > 0u;
}

static int
upnp_soap_action(const char *host, uint16_t port, const char *path,
                 const char *service, const char *action, const char *body_xml,
                 char *resp, size_t resp_cap)
{
    char soap[1536];
    int  slen = snprintf(soap, sizeof(soap),
                         "<?xml version=\"1.0\"?>\r\n"
                         "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                         "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
                         "<s:Body>"
                         "<u:%s xmlns:u=\"%s\">%s</u:%s>"
                         "</s:Body></s:Envelope>",
                         action, service, body_xml ? body_xml : "", action);
    if (slen <= 0 || (size_t) slen >= sizeof(soap))
        return 0;

    char req[2048];
    int  rlen = snprintf(req, sizeof(req),
                         "POST %s HTTP/1.0\r\n"
                         "Host: %s:%u\r\n"
                         "Content-Type: text/xml; charset=\"utf-8\"\r\n"
                         "SOAPAction: \"%s#%s\"\r\n"
                         "Content-Length: %d\r\n"
                         "Connection: close\r\n\r\n%s",
                         path, host, (unsigned) port, service, action, slen, soap);
    if (rlen <= 0 || (size_t) rlen >= sizeof(req))
        return 0;

    int n = upnp_http_exchange(host, port, req, (size_t) rlen, resp, resp_cap, 1000);
    if (n <= 0)
        return 0;
    return (strstr(resp, " 200 ") != NULL);
}

static int
upnp_discover_and_map(hub_nat_state_t *st, uint16_t local_port, uint16_t ext_port)
{
    static const char *targets[4] = {
        "urn:schemas-upnp-org:service:WANIPConnection:1",
        "urn:schemas-upnp-org:service:WANIPConnection:2",
        "urn:schemas-upnp-org:service:WANPPPConnection:1",
        "urn:schemas-upnp-org:device:InternetGatewayDevice:1"
    };

    nat_sock_t s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == NAT_INVALID_SOCK)
        return 0;

    struct sockaddr_in mcast;
    memset(&mcast, 0, sizeof(mcast));
    mcast.sin_family = AF_INET;
    mcast.sin_port   = htons(1900u);
    inet_pton(AF_INET, "239.255.255.250", &mcast.sin_addr);

    for (int t = 0; t < 4; t++) {
        char msearch[256];
        int  mlen = snprintf(msearch, sizeof(msearch),
                             "M-SEARCH * HTTP/1.1\r\n"
                             "HOST: 239.255.255.250:1900\r\n"
                             "MAN: \"ssdp:discover\"\r\n"
                             "MX: 1\r\n"
                             "ST: %s\r\n\r\n",
                             targets[t]);
        if (mlen > 0)
            sendto(s, msearch, mlen, 0, (struct sockaddr *) &mcast, (socklen_t) sizeof(mcast));
    }

    char location[256] = "";
    for (int tries = 0; tries < 6 && location[0] == '\0'; tries++) {
        if (nat_wait_readable(s, tries == 0 ? 450 : 120) <= 0)
            break;
        char               buf[1536];
        struct sockaddr_in from;
        socklen_t          flen = sizeof(from);
        int                n    = (int) recvfrom(s, buf, (int) sizeof(buf) - 1, 0,
                                                 (struct sockaddr *) &from, &flen);
        if (n <= 0)
            continue;
        buf[n] = '\0';
        const char *loc = nat_strcasestr(buf, "\nLOCATION:");
        if (!loc && nat_strcasestr(buf, "LOCATION:") == buf)
            loc = buf;
        if (loc) {
            loc = strchr(loc, ':');
            if (loc) {
                loc++;
                while (*loc == ' ' || *loc == '\t')
                    loc++;
                size_t i = 0;
                while (loc[i] && loc[i] != '\r' && loc[i] != '\n' && i + 1u < sizeof(location)) {
                    location[i] = loc[i];
                    i++;
                }
                location[i] = '\0';
            }
        }
    }
    nat_close_sock(s);

    if (location[0] == '\0')
        return 0;

    char     desc_host[64]  = "";
    uint16_t desc_port      = 80u;
    char     desc_path[256] = "";
    if (!upnp_parse_http_url(location, desc_host, sizeof(desc_host), &desc_port, desc_path, sizeof(desc_path)))
        return 0;

    char get_req[512];
    int  glen = snprintf(get_req, sizeof(get_req),
                         "GET %s HTTP/1.0\r\nHost: %s:%u\r\nConnection: close\r\n\r\n",
                         desc_path, desc_host, (unsigned) desc_port);
    char *xml = (char *) malloc(32768u);
    if (!xml)
        return 0;
    int xlen = upnp_http_exchange(desc_host, desc_port, get_req, (size_t) glen, xml, 32768u, 1000);
    if (xlen <= 0) {
        free(xml);
        return 0;
    }

    /* Locate WANIPConnection or WANPPPConnection service block */
    const char *svc = nat_strcasestr(xml, "WANIPConnection:");
    if (!svc)
        svc = nat_strcasestr(xml, "WANPPPConnection:");
    if (!svc) {
        free(xml);
        return 0;
    }
    /* Back up to <service> tag */
    const char *svc_start = svc;
    while (svc_start > xml && (size_t) (svc - svc_start) < 256u) {
        if (svc_start[0] == '<' && (svc_start[1] == 's' || svc_start[1] == 'S')
            && nat_strcasestr(svc_start, "<service>") == svc_start)
            break;
        svc_start--;
    }

    char service_type[96] = "";
    char ctrl_url[256]    = "";
    int  found            = upnp_extract_xml_tag(svc_start, "serviceType", service_type, sizeof(service_type))
        && upnp_extract_xml_tag(svc_start, "controlURL", ctrl_url, sizeof(ctrl_url));
    free(xml);
    if (!found)
        return 0;

    char     ctrl_host[64]  = "";
    uint16_t ctrl_port      = desc_port;
    char     ctrl_path[256] = "";
    if (strncmp(ctrl_url, "http://", 7) == 0) {
        if (!upnp_parse_http_url(ctrl_url, ctrl_host, sizeof(ctrl_host), &ctrl_port, ctrl_path, sizeof(ctrl_path)))
            return 0;
    } else {
        snprintf(ctrl_host, sizeof(ctrl_host), "%s", desc_host);
        if (ctrl_url[0] == '/')
            snprintf(ctrl_path, sizeof(ctrl_path), "%s", ctrl_url);
        else
            snprintf(ctrl_path, sizeof(ctrl_path), "/%s", ctrl_url);
    }

    char lan_str[32];
    nat_fmt_ip(st->lan_ip, lan_str, sizeof(lan_str));

    char body[512];
    snprintf(body, sizeof(body),
             "<NewRemoteHost></NewRemoteHost>"
             "<NewExternalPort>%u</NewExternalPort>"
             "<NewProtocol>UDP</NewProtocol>"
             "<NewInternalPort>%u</NewInternalPort>"
             "<NewInternalClient>%s</NewInternalClient>"
             "<NewEnabled>1</NewEnabled>"
             "<NewPortMappingDescription>86Box Virtual Hub</NewPortMappingDescription>"
             "<NewLeaseDuration>3600</NewLeaseDuration>",
             (unsigned) ext_port, (unsigned) local_port, lan_str);

    char soap_resp[2048];
    if (!upnp_soap_action(ctrl_host, ctrl_port, ctrl_path, service_type, "AddPortMapping",
                          body, soap_resp, sizeof(soap_resp)))
        return 0;

    st->upnp_mapped     = 1;
    st->mapped_ext_port = ext_port;
    snprintf(st->upnp_ctrl_host, sizeof(st->upnp_ctrl_host), "%s", ctrl_host);
    st->upnp_ctrl_port = ctrl_port;
    snprintf(st->upnp_ctrl_path, sizeof(st->upnp_ctrl_path), "%s", ctrl_path);
    snprintf(st->upnp_service, sizeof(st->upnp_service), "%s", service_type);

    /* Query WAN IP from IGD */
    if (upnp_soap_action(ctrl_host, ctrl_port, ctrl_path, service_type, "GetExternalIPAddress",
                         "", soap_resp, sizeof(soap_resp))) {
        char ext_ip_s[64] = "";
        if (upnp_extract_xml_tag(soap_resp, "NewExternalIPAddress", ext_ip_s, sizeof(ext_ip_s))) {
            struct in_addr in;
            if (inet_pton(AF_INET, ext_ip_s, &in) == 1)
                st->pub_ip = ntohl(in.s_addr);
        }
    }
    if (st->pub_ip != 0u)
        st->pub_port = ext_port;
    return 1;
}

/* ------------------------------------------------------------------ */
/* RFC 5389 STUN Binding Request (uses caller's exact UDP socket)      */
/* ------------------------------------------------------------------ */
int
net_hub_stun_probe(intptr_t udp_sock, const char *stun_host, uint16_t stun_port,
                   int timeout_ms, uint32_t *out_ip, uint16_t *out_port)
{
    nat_sock_t s = (nat_sock_t) udp_sock;
    if (s == NAT_INVALID_SOCK || !stun_host || stun_host[0] == '\0')
        return 0;

    struct sockaddr_in dst;
    if (!nat_resolve_ipv4(stun_host, stun_port ? stun_port : 3478u, &dst))
        return 0;

    uint8_t req[20];
    nat_wr16_be(req + 0, 0x0001u); /* Binding Request */
    nat_wr16_be(req + 2, 0x0000u); /* Message length = 0 */
    nat_wr32_be(req + 4, 0x2112a442u); /* RFC 5389 magic cookie */
    net_hub_random_bytes(req + 8, 12u);

    int tries = 2;
    int per_try = (timeout_ms > 200) ? (timeout_ms / tries) : timeout_ms;
    if (per_try < 100)
        per_try = 100;

    for (int t = 0; t < tries; t++) {
        sendto(s, (const char *) req, (int) sizeof(req), 0,
               (struct sockaddr *) &dst, (socklen_t) sizeof(dst));

        for (int pkt = 0; pkt < 8; pkt++) {
            if (nat_wait_readable(s, pkt == 0 ? per_try : 20) <= 0)
                break;

            uint8_t            resp[512];
            struct sockaddr_in from;
            socklen_t          flen = sizeof(from);
            int                n    = (int) recvfrom(s, (char *) resp, (int) sizeof(resp), 0,
                                                     (struct sockaddr *) &from, &flen);
            if (n < 20)
                continue;
            if (nat_rd16_be(resp + 0) != 0x0101u) /* Binding Success Response */
                continue;
            if (nat_rd32_be(resp + 4) != 0x2112a442u)
                continue;
            if (memcmp(resp + 8, req + 8, 12u) != 0)
                continue;

            uint16_t mlen = nat_rd16_be(resp + 2);
            size_t   end  = 20u + (size_t) mlen;
            if (end > (size_t) n)
                end = (size_t) n;

            size_t pos = 20u;
            while (pos + 4u <= end) {
                uint16_t atype = nat_rd16_be(resp + pos);
                uint16_t alen  = nat_rd16_be(resp + pos + 2);
                pos += 4u;
                if (pos + alen > end)
                    break;
                if (atype == 0x0020u && alen >= 8u && resp[pos + 1] == 0x01u) {
                    /* XOR-MAPPED-ADDRESS IPv4 */
                    uint16_t xport = (uint16_t) (nat_rd16_be(resp + pos + 2) ^ 0x2112u);
                    uint32_t xip   = nat_rd32_be(resp + pos + 4) ^ 0x2112a442u;
                    if (out_ip)
                        *out_ip = xip;
                    if (out_port)
                        *out_port = xport;
                    return 1;
                }
                if (atype == 0x0001u && alen >= 8u && resp[pos + 1] == 0x01u) {
                    /* MAPPED-ADDRESS IPv4 fallback */
                    if (out_ip)
                        *out_ip = nat_rd32_be(resp + pos + 4);
                    if (out_port)
                        *out_port = nat_rd16_be(resp + pos + 2);
                    return 1;
                }
                pos += (size_t) ((alen + 3u) & ~3u);
            }
        }
    }

    return 0;
}

void
net_hub_nat_discover(intptr_t udp_sock, uint16_t local_port, int try_port_map,
                     int skip_stun, hub_nat_state_t *st)
{
    if (!st)
        return;
    memset(st, 0, sizeof(*st));
    st->lan_port = local_port;
    detect_lan_and_gateway(&st->lan_ip, &st->gateway_ip);

    if (try_port_map && local_port != 0u && st->lan_ip != 0u) {
        uint32_t pmp_ip   = 0u;
        uint16_t pmp_port = 0u;
        if (st->gateway_ip != 0u
            && natpmp_request(st->gateway_ip, local_port, local_port, 3600u, &pmp_ip, &pmp_port)) {
            st->natpmp_mapped   = 1;
            st->mapped_ext_port = pmp_port ? pmp_port : local_port;
            if (pmp_ip != 0u) {
                st->pub_ip   = pmp_ip;
                st->pub_port = st->mapped_ext_port;
            }
        } else {
            upnp_discover_and_map(st, local_port, local_port);
        }
    }

    if (!skip_stun && udp_sock != (intptr_t) NAT_INVALID_SOCK) {
        uint32_t ip1 = 0u, ip2 = 0u;
        uint16_t p1  = 0u, p2  = 0u;
        int      ok1 = net_hub_stun_probe(udp_sock, "stun.cloudflare.com", 3478u, 700, &ip1, &p1);
        int      ok2 = net_hub_stun_probe(udp_sock, "stun.l.google.com", 19302u, 700, &ip2, &p2);
        if (ok1 || ok2) {
            st->stun_ok = 1;
            if (st->pub_ip == 0u)
                st->pub_ip = ok1 ? ip1 : ip2;
            if (!st->upnp_mapped && !st->natpmp_mapped)
                st->pub_port = ok1 ? p1 : p2;
            if (ok1 && ok2 && (p1 != p2 || ip1 != ip2))
                st->symmetric_nat = 1;
        }
    }

    char ip_s[32] = "";
    if (st->pub_ip != 0u)
        nat_fmt_ip(st->pub_ip, ip_s, sizeof(ip_s));
    else if (st->lan_ip != 0u)
        nat_fmt_ip(st->lan_ip, ip_s, sizeof(ip_s));

    if (st->upnp_mapped && st->pub_ip != 0u) {
        snprintf(st->summary, sizeof(st->summary), "UPnP mapped %s:%u", ip_s, (unsigned) st->pub_port);
    } else if (st->natpmp_mapped && st->pub_ip != 0u) {
        snprintf(st->summary, sizeof(st->summary), "NAT-PMP mapped %s:%u", ip_s, (unsigned) st->pub_port);
    } else if (st->stun_ok && st->symmetric_nat) {
        snprintf(st->summary, sizeof(st->summary), "Symmetric NAT/CGNAT (%s) - Relay needed", ip_s);
    } else if (st->stun_ok) {
        snprintf(st->summary, sizeof(st->summary), "STUN Cone NAT %s:%u", ip_s, (unsigned) st->pub_port);
    } else if (st->lan_ip != 0u) {
        snprintf(st->summary, sizeof(st->summary), "LAN %s:%u (no UPnP/STUN)", ip_s, (unsigned) local_port);
    } else {
        snprintf(st->summary, sizeof(st->summary), "Local only");
    }
}

void
net_hub_nat_renew(hub_nat_state_t *st)
{
    if (!st)
        return;
    if (st->natpmp_mapped && st->gateway_ip != 0u) {
        natpmp_request(st->gateway_ip, st->lan_port, st->mapped_ext_port, 3600u, NULL, NULL);
    } else if (st->upnp_mapped && st->upnp_ctrl_host[0] != '\0') {
        char lan_str[32];
        nat_fmt_ip(st->lan_ip, lan_str, sizeof(lan_str));
        char body[512];
        snprintf(body, sizeof(body),
                 "<NewRemoteHost></NewRemoteHost>"
                 "<NewExternalPort>%u</NewExternalPort>"
                 "<NewProtocol>UDP</NewProtocol>"
                 "<NewInternalPort>%u</NewInternalPort>"
                 "<NewInternalClient>%s</NewInternalClient>"
                 "<NewEnabled>1</NewEnabled>"
                 "<NewPortMappingDescription>86Box Virtual Hub</NewPortMappingDescription>"
                 "<NewLeaseDuration>3600</NewLeaseDuration>",
                 (unsigned) st->mapped_ext_port, (unsigned) st->lan_port, lan_str);
        char resp[1024];
        upnp_soap_action(st->upnp_ctrl_host, st->upnp_ctrl_port, st->upnp_ctrl_path,
                         st->upnp_service, "AddPortMapping", body, resp, sizeof(resp));
    }
}

void
net_hub_nat_unmap(hub_nat_state_t *st)
{
    if (!st)
        return;
    if (st->natpmp_mapped && st->gateway_ip != 0u) {
        natpmp_request(st->gateway_ip, st->lan_port, st->mapped_ext_port, 0u, NULL, NULL);
        st->natpmp_mapped = 0;
    }
    if (st->upnp_mapped && st->upnp_ctrl_host[0] != '\0') {
        char body[256];
        snprintf(body, sizeof(body),
                 "<NewRemoteHost></NewRemoteHost>"
                 "<NewExternalPort>%u</NewExternalPort>"
                 "<NewProtocol>UDP</NewProtocol>",
                 (unsigned) st->mapped_ext_port);
        char resp[1024];
        upnp_soap_action(st->upnp_ctrl_host, st->upnp_ctrl_port, st->upnp_ctrl_path,
                         st->upnp_service, "DeletePortMapping", body, resp, sizeof(resp));
        st->upnp_mapped = 0;
    }
}

/* ------------------------------------------------------------------ */
/* Relay URL Parser                                                    */
/* ------------------------------------------------------------------ */
int
net_hub_relay_parse_url(const char *url, int *scheme_out, char *host_out, size_t host_sz,
                        uint16_t *port_out, char *path_out, size_t path_sz)
{
    if (scheme_out)
        *scheme_out = HUB_RLY_SCHEME_NONE;
    if (host_out && host_sz > 0u)
        host_out[0] = '\0';
    if (port_out)
        *port_out = 0u;
    if (path_out && path_sz > 0u)
        snprintf(path_out, path_sz, "/");

    if (!url)
        return 0;
    while (*url == ' ' || *url == '\t')
        url++;
    if (url[0] == '\0')
        return 0;

    int         scheme   = HUB_RLY_SCHEME_UDP;
    uint16_t    def_port = (uint16_t) HUB_RELAY_UDP_PORT;
    const char *p        = url;

    if (strncmp(p, "wss://", 6) == 0 || strncmp(p, "https://", 8) == 0) {
        scheme   = HUB_RLY_SCHEME_WSS;
        def_port = 443u;
        p += (p[0] == 'w') ? 6 : 8;
    } else if (strncmp(p, "ws://", 5) == 0 || strncmp(p, "http://", 7) == 0) {
        scheme   = HUB_RLY_SCHEME_WS;
        def_port = (uint16_t) HUB_RELAY_WS_PORT;
        p += (p[0] == 'w') ? 5 : 7;
    } else if (strncmp(p, "udp://", 6) == 0) {
        scheme   = HUB_RLY_SCHEME_UDP;
        def_port = (uint16_t) HUB_RELAY_UDP_PORT;
        p += 6;
    } else if (strstr(p, ".ts.net") != NULL) {
        /* Bare Tailscale Funnel domain defaults to WSS on 443 */
        scheme   = HUB_RLY_SCHEME_WSS;
        def_port = 443u;
    }

    const char *slash = strchr(p, '/');
    const char *end   = slash ? slash : (p + strlen(p));
    while (end > p && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n'))
        end--;

    const char *colon = NULL;
    for (const char *c = p; c < end; c++) {
        if (*c == ':') {
            colon = c;
            break;
        }
    }

    size_t hlen = (size_t) ((colon ? colon : end) - p);
    if (hlen == 0u || hlen >= host_sz)
        return 0;
    if (host_out) {
        memcpy(host_out, p, hlen);
        host_out[hlen] = '\0';
    }

    uint16_t port = def_port;
    if (colon && colon + 1 < end) {
        int v = atoi(colon + 1);
        if (v > 0 && v <= 65535)
            port = (uint16_t) v;
    }

    if (path_out && path_sz > 0u && slash) {
        size_t plen = strlen(slash);
        while (plen > 0u && (slash[plen - 1u] == ' ' || slash[plen - 1u] == '\r' || slash[plen - 1u] == '\n'))
            plen--;
        if (plen >= path_sz)
            plen = path_sz - 1u;
        memcpy(path_out, slash, plen);
        path_out[plen] = '\0';
    }

    if (scheme_out)
        *scheme_out = scheme;
    if (port_out)
        *port_out = port;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Unified Relay Transport Link (UDP / WS / WSS)                       */
/* ------------------------------------------------------------------ */
#define RLY_QUEUE_CAP 64u

typedef struct rly_qmsg_t {
    uint16_t len;
    uint8_t  data[HUB_MAX_RELAY_PACKET];
} rly_qmsg_t;

#ifndef _WIN32
/* Runtime-loaded OpenSSL symbols for POSIX wss:// (zero link-time dep) */
typedef void *(*fn_TLS_client_method)(void);
typedef void *(*fn_SSL_CTX_new)(const void *);
typedef void (*fn_SSL_CTX_free)(void *);
typedef void *(*fn_SSL_new)(void *);
typedef void (*fn_SSL_free)(void *);
typedef int (*fn_SSL_set_fd)(void *, int);
typedef int (*fn_SSL_connect)(void *);
typedef int (*fn_SSL_read)(void *, void *, int);
typedef int (*fn_SSL_write)(void *, const void *, int);
typedef int (*fn_SSL_shutdown)(void *);
typedef long (*fn_SSL_ctrl)(void *, int, long, void *);

typedef struct posix_ssl_api_t {
    int                  tried;
    int                  ok;
    void                *lib;
    fn_TLS_client_method TLS_client_method;
    fn_SSL_CTX_new       SSL_CTX_new;
    fn_SSL_CTX_free      SSL_CTX_free;
    fn_SSL_new           SSL_new;
    fn_SSL_free          SSL_free;
    fn_SSL_set_fd        SSL_set_fd;
    fn_SSL_connect       SSL_connect;
    fn_SSL_read          SSL_read;
    fn_SSL_write         SSL_write;
    fn_SSL_shutdown      SSL_shutdown;
    fn_SSL_ctrl          SSL_ctrl;
} posix_ssl_api_t;

static posix_ssl_api_t g_ssl_api;

static int
posix_ssl_load(void)
{
    if (g_ssl_api.tried)
        return g_ssl_api.ok;
    g_ssl_api.tried = 1;
    const char *names[3] = { "libssl.so.3", "libssl.so.1.1", "libssl.so" };
    for (int i = 0; i < 3 && !g_ssl_api.lib; i++)
        g_ssl_api.lib = dlopen(names[i], RTLD_LAZY);
    if (!g_ssl_api.lib)
        return 0;

    g_ssl_api.TLS_client_method = (fn_TLS_client_method) dlsym(g_ssl_api.lib, "TLS_client_method");
    g_ssl_api.SSL_CTX_new       = (fn_SSL_CTX_new) dlsym(g_ssl_api.lib, "SSL_CTX_new");
    g_ssl_api.SSL_CTX_free      = (fn_SSL_CTX_free) dlsym(g_ssl_api.lib, "SSL_CTX_free");
    g_ssl_api.SSL_new           = (fn_SSL_new) dlsym(g_ssl_api.lib, "SSL_new");
    g_ssl_api.SSL_free          = (fn_SSL_free) dlsym(g_ssl_api.lib, "SSL_free");
    g_ssl_api.SSL_set_fd        = (fn_SSL_set_fd) dlsym(g_ssl_api.lib, "SSL_set_fd");
    g_ssl_api.SSL_connect       = (fn_SSL_connect) dlsym(g_ssl_api.lib, "SSL_connect");
    g_ssl_api.SSL_read          = (fn_SSL_read) dlsym(g_ssl_api.lib, "SSL_read");
    g_ssl_api.SSL_write         = (fn_SSL_write) dlsym(g_ssl_api.lib, "SSL_write");
    g_ssl_api.SSL_shutdown      = (fn_SSL_shutdown) dlsym(g_ssl_api.lib, "SSL_shutdown");
    g_ssl_api.SSL_ctrl          = (fn_SSL_ctrl) dlsym(g_ssl_api.lib, "SSL_ctrl");

    g_ssl_api.ok = (g_ssl_api.TLS_client_method && g_ssl_api.SSL_CTX_new && g_ssl_api.SSL_new
                    && g_ssl_api.SSL_set_fd && g_ssl_api.SSL_connect && g_ssl_api.SSL_read
                    && g_ssl_api.SSL_write && g_ssl_api.SSL_free && g_ssl_api.SSL_CTX_free);
    return g_ssl_api.ok;
}
#endif

struct hub_relay_link_t {
    int                scheme;
    char               host[HUB_HOST_MAX];
    uint16_t           port;
    char               path[128];

    /* UDP transport */
    nat_sock_t         udp_sock;
    int                have_udp_addr;
    struct sockaddr_in udp_addr;

    /* WS / WSS async worker & RX queue */
    volatile int       ready;
    volatile int       stop;
    uint64_t           last_try_ms;

    rly_qmsg_t         rx_q[RLY_QUEUE_CAP];
    uint32_t           rx_head;
    uint32_t           rx_tail;

#ifdef _WIN32
    CRITICAL_SECTION   q_lock;
    CRITICAL_SECTION   tx_lock;
    HANDLE             worker;
    HINTERNET          h_session;
    HINTERNET          h_connect;
    HINTERNET          h_ws;
    nat_sock_t         ws_sock; /* Used for plain ws:// */
#else
    pthread_mutex_t    q_lock;
    pthread_mutex_t    tx_lock;
    pthread_t          worker;
    int                worker_running;
    nat_sock_t         ws_sock;
    void              *ssl_ctx;
    void              *ssl;
#endif
};

static void
rly_q_push(hub_relay_link_t *rl, const uint8_t *data, size_t len)
{
    if (len == 0u || len > HUB_MAX_RELAY_PACKET)
        return;
#ifdef _WIN32
    EnterCriticalSection(&rl->q_lock);
#else
    pthread_mutex_lock(&rl->q_lock);
#endif
    uint32_t next = (rl->rx_tail + 1u) % RLY_QUEUE_CAP;
    if (next != rl->rx_head) {
        rl->rx_q[rl->rx_tail].len = (uint16_t) len;
        memcpy(rl->rx_q[rl->rx_tail].data, data, len);
        rl->rx_tail = next;
    }
#ifdef _WIN32
    LeaveCriticalSection(&rl->q_lock);
#else
    pthread_mutex_unlock(&rl->q_lock);
#endif
}

/* Raw stream read/write for ws:// (and POSIX wss:// via dlopen libssl) */
static int
rly_stream_write_all(hub_relay_link_t *rl, const uint8_t *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        int n = -1;
#ifndef _WIN32
        if (rl->ssl)
            n = g_ssl_api.SSL_write(rl->ssl, buf + sent, (int) (len - sent));
        else
#endif
            n = (int) send(rl->ws_sock, (const char *) (buf + sent), (int) (len - sent), 0);
        if (n <= 0)
            return 0;
        sent += (size_t) n;
    }
    return 1;
}

static int
rly_stream_read_exact(hub_relay_link_t *rl, uint8_t *buf, size_t len)
{
    size_t got = 0;
    while (got < len && !rl->stop) {
        int n = -1;
#ifndef _WIN32
        if (rl->ssl)
            n = g_ssl_api.SSL_read(rl->ssl, buf + got, (int) (len - got));
        else
#endif
            n = (int) recv(rl->ws_sock, (char *) (buf + got), (int) (len - got), 0);
        if (n <= 0)
            return 0;
        got += (size_t) n;
    }
    return got == len;
}

/* RFC 6455 Client->Server masked binary frame send */
static int
rly_ws_send_frame(hub_relay_link_t *rl, uint8_t opcode, const uint8_t *payload, size_t len)
{
    if (len > HUB_MAX_RELAY_PACKET)
        return 0;
    uint8_t frame[14 + HUB_MAX_RELAY_PACKET];
    size_t  hdr = 0;
    frame[hdr++] = (uint8_t) (0x80u | (opcode & 0x0fu));
    if (len < 126u) {
        frame[hdr++] = (uint8_t) (0x80u | len);
    } else {
        frame[hdr++] = (uint8_t) (0x80u | 126u);
        nat_wr16_be(frame + hdr, (uint16_t) len);
        hdr += 2u;
    }
    uint8_t mask[4];
    net_hub_random_bytes(mask, 4u);
    memcpy(frame + hdr, mask, 4u);
    hdr += 4u;
    for (size_t i = 0; i < len; i++)
        frame[hdr + i] = (uint8_t) (payload[i] ^ mask[i & 3u]);
    return rly_stream_write_all(rl, frame, hdr + len);
}

/* RFC 6455 Client Upgrade Handshake over plain TCP or POSIX TLS */
static int
rly_ws_client_handshake(hub_relay_link_t *rl)
{
    uint8_t key_raw[16];
    net_hub_random_bytes(key_raw, sizeof(key_raw));
    char key_b64[32];
    net_hub_b64_std_encode(key_raw, sizeof(key_raw), key_b64, sizeof(key_b64));

    char req[512];
    int  rlen = snprintf(req, sizeof(req),
                         "GET %s HTTP/1.1\r\n"
                         "Host: %s:%u\r\n"
                         "Upgrade: websocket\r\n"
                         "Connection: Upgrade\r\n"
                         "Sec-WebSocket-Key: %s\r\n"
                         "Sec-WebSocket-Version: 13\r\n\r\n",
                         rl->path[0] ? rl->path : "/", rl->host, (unsigned) rl->port, key_b64);
    if (rlen <= 0 || !rly_stream_write_all(rl, (const uint8_t *) req, (size_t) rlen))
        return 0;

    char   resp[1024];
    size_t got = 0;
    while (got + 1u < sizeof(resp) && !rl->stop) {
        uint8_t ch = 0;
        if (!rly_stream_read_exact(rl, &ch, 1u))
            return 0;
        resp[got++] = (char) ch;
        resp[got]   = '\0';
        if (got >= 4u && memcmp(resp + got - 4u, "\r\n\r\n", 4u) == 0)
            break;
    }
    if (strstr(resp, " 101 ") == NULL)
        return 0;

    /* Verify Sec-WebSocket-Accept */
    char cat[128];
    snprintf(cat, sizeof(cat), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key_b64);
    uint8_t sha[20];
    net_hub_sha1((const uint8_t *) cat, strlen(cat), sha);
    char expected_accept[48];
    net_hub_b64_std_encode(sha, sizeof(sha), expected_accept, sizeof(expected_accept));
    return (strstr(resp, expected_accept) != NULL);
}

static void
rly_ws_read_loop(hub_relay_link_t *rl)
{
    uint8_t payload[HUB_MAX_RELAY_PACKET];
    while (!rl->stop) {
        uint8_t hdr[2];
        if (!rly_stream_read_exact(rl, hdr, 2u))
            break;
        uint8_t opcode = hdr[0] & 0x0fu;
        int     masked = !!(hdr[1] & 0x80u);
        uint64_t plen  = (uint64_t) (hdr[1] & 0x7fu);
        if (plen == 126u) {
            uint8_t ext[2];
            if (!rly_stream_read_exact(rl, ext, 2u))
                break;
            plen = nat_rd16_be(ext);
        } else if (plen == 127u) {
            uint8_t ext[8];
            if (!rly_stream_read_exact(rl, ext, 8u))
                break;
            plen = ((uint64_t) nat_rd32_be(ext) << 32) | nat_rd32_be(ext + 4);
        }
        uint8_t mask[4] = { 0, 0, 0, 0 };
        if (masked && !rly_stream_read_exact(rl, mask, 4u))
            break;
        if (plen > sizeof(payload)) {
            /* Drain oversized frame or bail */
            break;
        }
        if (plen > 0u && !rly_stream_read_exact(rl, payload, (size_t) plen))
            break;
        if (masked) {
            for (size_t i = 0; i < (size_t) plen; i++)
                payload[i] ^= mask[i & 3u];
        }
        if (opcode == 0x02u || opcode == 0x01u) {
            rly_q_push(rl, payload, (size_t) plen);
        } else if (opcode == 0x09u) { /* Ping -> Pong */
#ifdef _WIN32
            EnterCriticalSection(&rl->tx_lock);
#else
            pthread_mutex_lock(&rl->tx_lock);
#endif
            rly_ws_send_frame(rl, 0x0au, payload, (size_t) plen);
#ifdef _WIN32
            LeaveCriticalSection(&rl->tx_lock);
#else
            pthread_mutex_unlock(&rl->tx_lock);
#endif
        } else if (opcode == 0x08u) { /* Close */
            break;
        }
    }
}

#ifdef _WIN32
static DWORD WINAPI
rly_win_worker(LPVOID arg)
{
    hub_relay_link_t *rl = (hub_relay_link_t *) arg;

    if (rl->scheme == HUB_RLY_SCHEME_WS) {
        while (!rl->stop) {
            nat_sock_t s = nat_tcp_connect_timeout(rl->host, rl->port, 3000);
            if (s == NAT_INVALID_SOCK) {
                for (int i = 0; i < 30 && !rl->stop; i++)
                    Sleep(100);
                continue;
            }
            rl->ws_sock = s;
            if (rly_ws_client_handshake(rl)) {
                rl->ready = 1;
                rly_ws_read_loop(rl);
            }
            rl->ready = 0;
            EnterCriticalSection(&rl->tx_lock);
            if (rl->ws_sock != NAT_INVALID_SOCK) {
                nat_close_sock(rl->ws_sock);
                rl->ws_sock = NAT_INVALID_SOCK;
            }
            LeaveCriticalSection(&rl->tx_lock);
            for (int i = 0; i < 30 && !rl->stop; i++)
                Sleep(100);
        }
        return 0;
    }

    /* Native WinHTTP TLS WebSocket (wss://) */
    wchar_t whost[HUB_HOST_MAX];
    wchar_t wpath[128];
    MultiByteToWideChar(CP_UTF8, 0, rl->host, -1, whost, HUB_HOST_MAX);
    MultiByteToWideChar(CP_UTF8, 0, rl->path[0] ? rl->path : "/", -1, wpath, 128);

    while (!rl->stop) {
        HINTERNET hSess = WinHttpOpen(L"86Box-hub/2.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        HINTERNET hConn = NULL;
        HINTERNET hReq  = NULL;
        HINTERNET hWs   = NULL;

        if (hSess) {
            WinHttpSetTimeouts(hSess, 4000, 4000, 5000, 0);
            hConn = WinHttpConnect(hSess, whost, rl->port, 0);
        }
        if (hConn) {
            hReq = WinHttpOpenRequest(hConn, L"GET", wpath, NULL, WINHTTP_NO_REFERER,
                                      WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        }
        if (hReq
            && WinHttpSetOption(hReq, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, NULL, 0)
            && WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)
            && WinHttpReceiveResponse(hReq, NULL)) {
            hWs = WinHttpWebSocketCompleteUpgrade(hReq, 0);
        }
        if (hReq)
            WinHttpCloseHandle(hReq);

        if (hWs) {
            EnterCriticalSection(&rl->tx_lock);
            rl->h_session = hSess;
            rl->h_connect = hConn;
            rl->h_ws      = hWs;
            rl->ready     = 1;
            LeaveCriticalSection(&rl->tx_lock);

            uint8_t msg[HUB_MAX_RELAY_PACKET];
            size_t  acc = 0;
            while (!rl->stop) {
                DWORD                          got   = 0;
                WINHTTP_WEB_SOCKET_BUFFER_TYPE btype = WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE;
                DWORD                          err   = WinHttpWebSocketReceive(hWs, msg + acc,
                                                                               (DWORD) (sizeof(msg) - acc),
                                                                               &got, &btype);
                if (err != NO_ERROR)
                    break;
                if (btype == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE)
                    break;
                acc += (size_t) got;
                if (btype == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE
                    || btype == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
                    if (acc > 0u)
                        rly_q_push(rl, msg, acc);
                    acc = 0;
                } else if (acc >= sizeof(msg)) {
                    acc = 0;
                }
            }

            EnterCriticalSection(&rl->tx_lock);
            rl->ready     = 0;
            rl->h_ws      = NULL;
            rl->h_connect = NULL;
            rl->h_session = NULL;
            LeaveCriticalSection(&rl->tx_lock);
            WinHttpCloseHandle(hWs);
        }
        if (hConn)
            WinHttpCloseHandle(hConn);
        if (hSess)
            WinHttpCloseHandle(hSess);

        for (int i = 0; i < 30 && !rl->stop; i++)
            Sleep(100);
    }
    return 0;
}
#else
static void *
rly_posix_worker(void *arg)
{
    hub_relay_link_t *rl = (hub_relay_link_t *) arg;
    while (!rl->stop) {
        if (rl->scheme == HUB_RLY_SCHEME_WSS && !posix_ssl_load()) {
            usleep(1000000);
            continue;
        }
        nat_sock_t s = nat_tcp_connect_timeout(rl->host, rl->port, 3000);
        if (s == NAT_INVALID_SOCK) {
            for (int i = 0; i < 30 && !rl->stop; i++)
                usleep(100000);
            continue;
        }
        rl->ws_sock = s;
        int tls_ok  = 1;
        if (rl->scheme == HUB_RLY_SCHEME_WSS) {
            tls_ok      = 0;
            rl->ssl_ctx = g_ssl_api.SSL_CTX_new(g_ssl_api.TLS_client_method());
            if (rl->ssl_ctx) {
                rl->ssl = g_ssl_api.SSL_new(rl->ssl_ctx);
                if (rl->ssl) {
                    if (g_ssl_api.SSL_ctrl) /* SSL_CTRL_SET_TLSEXT_HOSTNAME = 55, TLSEXT_NAMETYPE_host_name = 0 */
                        g_ssl_api.SSL_ctrl(rl->ssl, 55, 0, (void *) rl->host);
                    g_ssl_api.SSL_set_fd(rl->ssl, s);
                    if (g_ssl_api.SSL_connect(rl->ssl) == 1)
                        tls_ok = 1;
                }
            }
        }
        if (tls_ok && rly_ws_client_handshake(rl)) {
            rl->ready = 1;
            rly_ws_read_loop(rl);
        }
        rl->ready = 0;
        pthread_mutex_lock(&rl->tx_lock);
        if (rl->ssl) {
            if (g_ssl_api.SSL_shutdown)
                g_ssl_api.SSL_shutdown(rl->ssl);
            g_ssl_api.SSL_free(rl->ssl);
            rl->ssl = NULL;
        }
        if (rl->ssl_ctx) {
            g_ssl_api.SSL_CTX_free(rl->ssl_ctx);
            rl->ssl_ctx = NULL;
        }
        if (rl->ws_sock != NAT_INVALID_SOCK) {
            nat_close_sock(rl->ws_sock);
            rl->ws_sock = NAT_INVALID_SOCK;
        }
        pthread_mutex_unlock(&rl->tx_lock);
        for (int i = 0; i < 30 && !rl->stop; i++)
            usleep(100000);
    }
    return NULL;
}
#endif

hub_relay_link_t *
net_hub_relay_link_create(const char *url, intptr_t shared_udp_sock)
{
    int      scheme = HUB_RLY_SCHEME_NONE;
    char     host[HUB_HOST_MAX];
    uint16_t port = 0u;
    char     path[128];

    if (!net_hub_relay_parse_url(url, &scheme, host, sizeof(host), &port, path, sizeof(path)))
        return NULL;

    hub_relay_link_t *rl = (hub_relay_link_t *) calloc(1, sizeof(hub_relay_link_t));
    if (!rl)
        return NULL;

    rl->scheme   = scheme;
    rl->port     = port;
    rl->udp_sock = (nat_sock_t) shared_udp_sock;
    rl->ws_sock  = NAT_INVALID_SOCK;
    snprintf(rl->host, sizeof(rl->host), "%s", host);
    snprintf(rl->path, sizeof(rl->path), "%s", path);

#ifdef _WIN32
    InitializeCriticalSection(&rl->q_lock);
    InitializeCriticalSection(&rl->tx_lock);
#else
    pthread_mutex_init(&rl->q_lock, NULL);
    pthread_mutex_init(&rl->tx_lock, NULL);
#endif

    if (scheme == HUB_RLY_SCHEME_UDP) {
        if (nat_resolve_ipv4(rl->host, rl->port, &rl->udp_addr)) {
            rl->have_udp_addr = 1;
            rl->ready         = 1;
        }
    } else {
#ifdef _WIN32
        rl->worker = CreateThread(NULL, 0, rly_win_worker, rl, 0, NULL);
#else
        if (pthread_create(&rl->worker, NULL, rly_posix_worker, rl) == 0)
            rl->worker_running = 1;
#endif
    }

    return rl;
}

void
net_hub_relay_link_destroy(hub_relay_link_t *rl)
{
    if (!rl)
        return;
    rl->stop  = 1;
    rl->ready = 0;

#ifdef _WIN32
    EnterCriticalSection(&rl->tx_lock);
    if (rl->h_ws)
        WinHttpWebSocketClose(rl->h_ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, NULL, 0);
    if (rl->ws_sock != NAT_INVALID_SOCK) {
        shutdown(rl->ws_sock, SD_BOTH);
        nat_close_sock(rl->ws_sock);
        rl->ws_sock = NAT_INVALID_SOCK;
    }
    LeaveCriticalSection(&rl->tx_lock);
    if (rl->worker) {
        WaitForSingleObject(rl->worker, 2500);
        CloseHandle(rl->worker);
    }
    DeleteCriticalSection(&rl->q_lock);
    DeleteCriticalSection(&rl->tx_lock);
#else
    pthread_mutex_lock(&rl->tx_lock);
    if (rl->ws_sock != NAT_INVALID_SOCK)
        shutdown(rl->ws_sock, SHUT_RDWR);
    pthread_mutex_unlock(&rl->tx_lock);
    if (rl->worker_running)
        pthread_join(rl->worker, NULL);
    pthread_mutex_destroy(&rl->q_lock);
    pthread_mutex_destroy(&rl->tx_lock);
#endif
    free(rl);
}

int
net_hub_relay_link_poll_connect(hub_relay_link_t *rl, uint64_t now_ms)
{
    if (!rl)
        return 0;
    if (rl->scheme == HUB_RLY_SCHEME_UDP && !rl->have_udp_addr && (now_ms - rl->last_try_ms) >= 3000ULL) {
        rl->last_try_ms = now_ms;
        if (nat_resolve_ipv4(rl->host, rl->port, &rl->udp_addr)) {
            rl->have_udp_addr = 1;
            rl->ready         = 1;
        }
    }
    return rl->ready;
}

int
net_hub_relay_link_is_ready(const hub_relay_link_t *rl)
{
    return rl ? rl->ready : 0;
}

int
net_hub_relay_link_scheme(const hub_relay_link_t *rl)
{
    return rl ? rl->scheme : HUB_RLY_SCHEME_NONE;
}

int
net_hub_relay_link_matches_udp(const hub_relay_link_t *rl, uint32_t src_ip_host, uint16_t src_port_host)
{
    if (!rl || rl->scheme != HUB_RLY_SCHEME_UDP || !rl->have_udp_addr)
        return 0;
    return ntohl(rl->udp_addr.sin_addr.s_addr) == src_ip_host
        && ntohs(rl->udp_addr.sin_port) == src_port_host;
}

int
net_hub_relay_link_send(hub_relay_link_t *rl, const uint8_t *msg, size_t len)
{
    if (!rl || !rl->ready || !msg || len == 0u || len > HUB_MAX_RELAY_PACKET)
        return 0;

    if (rl->scheme == HUB_RLY_SCHEME_UDP) {
        if (!rl->have_udp_addr || rl->udp_sock == NAT_INVALID_SOCK)
            return 0;
        int n = (int) sendto(rl->udp_sock, (const char *) msg, (int) len, 0,
                             (const struct sockaddr *) &rl->udp_addr, (socklen_t) sizeof(rl->udp_addr));
        return n == (int) len;
    }

    int ok = 0;
#ifdef _WIN32
    EnterCriticalSection(&rl->tx_lock);
    if (rl->scheme == HUB_RLY_SCHEME_WSS && rl->h_ws) {
        DWORD err = WinHttpWebSocketSend(rl->h_ws, WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE,
                                         (PVOID) msg, (DWORD) len);
        ok        = (err == NO_ERROR);
    } else if (rl->scheme == HUB_RLY_SCHEME_WS && rl->ws_sock != NAT_INVALID_SOCK) {
        ok = rly_ws_send_frame(rl, 0x02u, msg, len);
    }
    LeaveCriticalSection(&rl->tx_lock);
#else
    pthread_mutex_lock(&rl->tx_lock);
    if (rl->ws_sock != NAT_INVALID_SOCK)
        ok = rly_ws_send_frame(rl, 0x02u, msg, len);
    pthread_mutex_unlock(&rl->tx_lock);
#endif
    return ok;
}

int
net_hub_relay_link_recv(hub_relay_link_t *rl, uint8_t *out, size_t out_cap)
{
    if (!rl || rl->scheme == HUB_RLY_SCHEME_UDP || !out || out_cap == 0u)
        return 0;

    int got = 0;
#ifdef _WIN32
    EnterCriticalSection(&rl->q_lock);
#else
    pthread_mutex_lock(&rl->q_lock);
#endif
    if (rl->rx_head != rl->rx_tail) {
        const rly_qmsg_t *m = &rl->rx_q[rl->rx_head];
        size_t            n = (m->len <= out_cap) ? m->len : out_cap;
        memcpy(out, m->data, n);
        rl->rx_head = (rl->rx_head + 1u) % RLY_QUEUE_CAP;
        got         = (int) n;
    }
#ifdef _WIN32
    LeaveCriticalSection(&rl->q_lock);
#else
    pthread_mutex_unlock(&rl->q_lock);
#endif
    return got;
}
