/* Network tile rendering: distributed worker server + client.
 * Protocol: client sends "x y w h\n", server replies with the full
 * width*height*3 float frame (crop applied server-side). */
#ifndef NORA_TILENET_H
#define NORA_TILENET_H
#include "render.h"
#include "scene.h"

typedef struct nora_tile_server nora_tile_server;

/* Start serving tile renders of `scene` (must outlive the server and
 * stay built) with base settings `st` on `port`. NULL on failure. */
nora_tile_server *nora_tile_server_start(nora_scene *scene,
                                         const nora_settings *st, int port);
void nora_tile_server_stop(nora_tile_server *srv);
int nora_tile_server_port(const nora_tile_server *srv);
int nora_tile_server_served(const nora_tile_server *srv);

/* Fetch a full frame from a tile server at host:port into img
 * (width*height*3 floats). 0 on success. */
int nora_tile_client_fetch(const char *host, int port, int width, int height,
                           float *img);

#endif
