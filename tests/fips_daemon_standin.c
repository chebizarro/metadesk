/* What a FIPS daemon is to a daemon-mode metadesk host, without the daemon
 * (md-yqcl.4): a mesh node carrying a given key whose stream port delivers to
 * a local TCP listener, as fipsd's TUN device delivers to the host's socket.
 * It lets an embedded-mode client be tested against a daemon-mode host with
 * no privileges and no TUN device. Bytes are passed through untouched: TLS
 * and the session token stay between client and host.
 *
 *   fips_daemon_standin KEYHEX UDP_PORT MESH_PORT TCP_PORT
 *
 * Throwaway keys only. Prints "standin: ready NPUB" once it listens. */
#include <fips/node.h>

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static uint16_t g_tcp_port;

static int send_all(int fd, const char *buf, size_t len) {
    while (len) {
#ifdef MSG_NOSIGNAL
        ssize_t n = send(fd, buf, len, MSG_NOSIGNAL);
#else
        ssize_t n = send(fd, buf, len, 0);
#endif
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd p = { .fd = fd, .events = POLLOUT };
            if (poll(&p, 1, -1) < 0 && errno != EINTR) return -1;
            continue;
        }
        if (n <= 0) return -1;
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

/* One mesh connection, both directions, until either side ends. */
static void *carry(void *arg) {
    int mesh = (int)(intptr_t)arg;
    int tcp = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(g_tcp_port) };
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (tcp < 0 || connect(tcp, (struct sockaddr *)&to, sizeof(to)) != 0) {
        printf("standin: nothing listens on 127.0.0.1:%u\n", g_tcp_port);
    } else {
        printf("standin: carrying a connection to 127.0.0.1:%u\n", g_tcp_port);
        struct pollfd fds[2] = { { .fd = mesh, .events = POLLIN }, { .fd = tcp, .events = POLLIN } };
        char buf[16384];
        for (bool open = true; open;) {
            if (poll(fds, 2, -1) < 0) { if (errno == EINTR) continue; break; }
            for (int i = 0; i < 2 && open; ++i) {
                if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                ssize_t n = recv(fds[i].fd, buf, sizeof(buf), 0);
                if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                if (n <= 0 || send_all(fds[1 - i].fd, buf, (size_t)n) != 0) open = false;
            }
        }
        printf("standin: connection ended\n");
    }
    fflush(stdout);
    if (tcp >= 0) close(tcp);
    close(mesh);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc != 5 || strlen(argv[1]) != 64) return 2;
    uint8_t key[32];
    for (int i = 0; i < 32; ++i) {
        unsigned byte;
        if (sscanf(argv[1] + 2 * i, "%2x", &byte) != 1) return 2;
        key[i] = (uint8_t)byte;
    }
    g_tcp_port = (uint16_t)atoi(argv[4]);
    setvbuf(stdout, NULL, _IOLBF, 0);
#ifdef SO_NOSIGPIPE
    signal(SIGPIPE, SIG_IGN); /* a test helper, not the library: its own TCP leg */
#endif

    char yaml[128], error[256] = "";
    snprintf(yaml, sizeof(yaml), "transports:\n  udp: {bind_addr: '127.0.0.1:%d'}\n", atoi(argv[2]));
    fips_node_config *config = NULL;
    fips_node *node = NULL;
    fips_listener *listener = NULL;
    int r = fips_node_config_new(&config);
    if (!r) r = fips_node_config_set_yaml(config, yaml, 0);
    if (!r) r = fips_node_config_set_secret_key(config, key);
    if (!r) r = fips_node_create(config, &node, error, sizeof(error));
    fips_node_config_free(config);
    if (!r) r = fips_node_start(node);
    if (!r) r = fips_stream_listen(node, (uint16_t)atoi(argv[3]), &listener);
    fips_node_status status;
    if (!r) r = fips_node_status_get(node, &status);
    if (r) {
        fprintf(stderr, "standin: %s %s\n", strerror(r), error);
        return 1;
    }
    printf("standin: ready %s\n", status.npub);
    for (;;) {
        fips_socket_t fd;
        char npub[FIPS_NPUB_MAX];
        r = fips_stream_accept(listener, 0, &fd, npub, NULL);
        if (r == ETIMEDOUT) continue;
        if (r) break;
        pthread_t tid;
        if (pthread_create(&tid, NULL, carry, (void *)(intptr_t)fd) != 0) close(fd);
        else pthread_detach(tid);
    }
    return 0;
}
