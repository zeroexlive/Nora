/* Embed Nora: cc -Iinclude examples/api_hello.c -Lbuild -lnora_api -o api_hello */
#include "nora/nora.h"
#include <stdio.h>
int main(void) {
    nora_engine *e = nora_engine_create();
    printf("Nora %s embree=%d oidn=%d\n", nora_api_version(),
           nora_api_has_feature("embree"), nora_api_has_feature("oidn"));
    if (nora_engine_load(e, "cornell") != 0) { printf("%s\n", nora_engine_error(e)); return 1; }
    nora_engine_set_size(e, 256, 256);
    nora_engine_set_spp(e, 64);
    nora_engine_set_integrator(e, NORA_API_PT);
    if (nora_engine_render_to_file(e, "api_hello.png") != 0) {
        printf("%s\n", nora_engine_error(e)); return 1;
    }
    nora_engine_destroy(e);
    return 0;
}
