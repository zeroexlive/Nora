/* Network tile rendering server/client. MIT License. */
#include "tilenet.h"
#include "nthread.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

struct nora_tile_server {
    nora_scene *scene;
    nora_settings st;
    int listen_sock;
    int port;
    volatile int stop;
    volatile int served;
    nthread thread;
};

static void server_run(void *arg) {
    nora_tile_server *srv = (nora_tile_server *)arg;
    while (!srv->stop) {
        fd_set rf;
        struct timeval tv;
        int cs;
        FD_ZERO(&rf);
        FD_SET(srv->listen_sock, &rf);
        tv.tv_sec = 0;
        tv.tv_usec = 200000;
        if (select(srv->listen_sock + 1, &rf, NULL, NULL, &tv) <= 0) continue;
        cs = accept(srv->listen_sock, NULL, NULL);
        if (cs < 0) continue;
        {
            char buf[128];
            int n, tx, ty, tw, th;
            float *img;
            nora_settings tst = srv->st;
            n = (int)recv(cs, buf, sizeof buf - 1, 0);
            if (n <= 0) { close(cs); continue; }
            buf[n] = 0;
            if (sscanf(buf, "%d %d %d %d", &tx, &ty, &tw, &th) != 4) {
                close(cs);
                continue;
            }
            tst.crop_x0 = tx; tst.crop_y0 = ty;
            tst.crop_x1 = tx + tw; tst.crop_y1 = ty + th;
            tst.integrator = NORA_INT_PT;
            img = (float *)malloc(sizeof(float) * 3 *
                                  (size_t)srv->st.width * srv->st.height);
            if (img && nora_render_blocking(srv->scene, &tst, img, NULL) == 0) {
                size_t total = sizeof(float) * 3 * (size_t)srv->st.width *
                               srv->st.height, sent = 0;
                while (sent < total) {
                    ssize_t w = send(cs, (char *)img + sent, total - sent, 0);
                    if (w <= 0) break;
                    sent += (size_t)w;
                }
                if (sent == total) srv->served++;
            }
            free(img);
            close(cs);
        }
    }
}

nora_tile_server *nora_tile_server_start(nora_scene *scene,
                                         const nora_settings *st, int port) {
    nora_tile_server *srv = (nora_tile_server *)calloc(1, sizeof *srv);
    struct sockaddr_in addr;
    int one = 1;
    if (!srv) return NULL;
    srv->scene = scene;
    srv->st = *st;
    srv->port = port;
    srv->listen_sock = socket(AF_INET, SOCK_STREAM, 0);
    if (srv->listen_sock < 0) { free(srv); return NULL; }
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = INADDR_ANY;
    setsockopt(srv->listen_sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(srv->listen_sock, (struct sockaddr *)&addr, sizeof addr) != 0 ||
        listen(srv->listen_sock, 4) != 0) {
        close(srv->listen_sock);
        free(srv);
        return NULL;
    }
    if (port == 0) {
        socklen_t len = sizeof addr;
        if (getsockname(srv->listen_sock, (struct sockaddr *)&addr, &len) == 0)
            srv->port = ntohs(addr.sin_port);
    }
    if (nthread_start(&srv->thread, server_run, srv) != 0) {
        close(srv->listen_sock);
        free(srv);
        return NULL;
    }
    return srv;
}

void nora_tile_server_stop(nora_tile_server *srv) {
    if (!srv) return;
    srv->stop = 1;
    nthread_join(&srv->thread);
    close(srv->listen_sock);
    free(srv);
}

int nora_tile_server_port(const nora_tile_server *srv) {
    return srv ? srv->port : 0;
}
int nora_tile_server_served(const nora_tile_server *srv) {
    return srv ? srv->served : 0;
}

int nora_tile_client_fetch(const char *host, int port, int width, int height,
                           float *img) {
    int cs;
    struct sockaddr_in addr;
    char req[128];
    size_t total = sizeof(float) * 3 * (size_t)width * height, got = 0;
    if (!host || !img || width <= 0 || height <= 0) return -1;
    cs = socket(AF_INET, SOCK_STREAM, 0);
    if (cs < 0) return -1;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1 ||
        connect(cs, (struct sockaddr *)&addr, sizeof addr) != 0) {
        close(cs);
        return -1;
    }
    snprintf(req, sizeof req, "0 0 %d %d\n", width, height);
    if (send(cs, req, strlen(req), 0) < 0) { close(cs); return -1; }
    while (got < total) {
        ssize_t r = recv(cs, (char *)img + got, total - got, 0);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(cs);
    return got == total ? 0 : -1;
}
