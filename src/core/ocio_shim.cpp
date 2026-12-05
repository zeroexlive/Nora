#include "ocio_shim.h"
#include <OpenColorIO/OpenColorIO.h>
#include <cstring>
namespace OCIO = OCIO_NAMESPACE;
extern "C" int nora_ocio_apply_lib(const char *config_path, float *rgb, int npix) {
    try {
        OCIO::ConstConfigRcPtr config = OCIO::Config::CreateFromFile(config_path);
        OCIO::ConstProcessorRcPtr proc;
        const char *display = config->getDefaultDisplay();
        const char *view = display ? config->getDefaultView(display) : nullptr;
        if (display && view) {
            proc = config->getProcessor(OCIO::ROLE_SCENE_LINEAR, display, view,
                                        OCIO::TRANSFORM_DIR_FORWARD);
        } else {
            int n = config->getNumColorSpaces();
            if (n == 0) return -1;
            const char *cs = config->getColorSpaceNameByIndex(0);
            proc = config->getProcessor(cs, OCIO::ROLE_SCENE_LINEAR);
            /* apply inverse: colorspace -> scene_linear is from_reference;
             * we want the authored transform applied to pixels */
            proc = config->getProcessor(OCIO::ROLE_SCENE_LINEAR, cs);
        }
        OCIO::ConstCPUProcessorRcPtr cpu = proc->getDefaultCPUProcessor();
        /* OCIO works on RGBA or packed RGB via ImageDesc with alpha stride */
        for (int i = 0; i < npix; i++) {
            float px[4] = { rgb[3*i], rgb[3*i+1], rgb[3*i+2], 1.0f };
            cpu->applyRGBA(px);
            rgb[3*i] = px[0]; rgb[3*i+1] = px[1]; rgb[3*i+2] = px[2];
        }
        return 0;
    } catch (...) {
        return -1;
    }
}
