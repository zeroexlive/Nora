/* Nora - OpenEXR multi-layer / deep / Cryptomatte writer. MIT License. */
#include "exr_shim.h"
#include <OpenEXR/ImfChannelList.h>
#include <OpenEXR/ImfDeepFrameBuffer.h>
#include <OpenEXR/ImfDeepScanLineOutputFile.h>
#include <OpenEXR/ImfFrameBuffer.h>
#include <OpenEXR/ImfHeader.h>
#include <OpenEXR/ImfOutputFile.h>
#include <OpenEXR/ImfStringAttribute.h>
#include <cstring>
#include <string>
#include <vector>

using namespace OPENEXR_IMF_NAMESPACE;
using namespace IMATH_NAMESPACE;

extern "C" int nora_exr_write_layers(const char *path, const nora_exr_layer *layers, int nlayers,
                                     const float *crypto_ids, const char *crypto_manifest,
                                     int w, int h) {
    try {
        Header header(w, h);
        std::vector<std::string> names;
        std::vector<float> crypto;   /* interleaved RGBA */
        for (int i = 0; i < nlayers; i++) {
            const char *ch[3] = { "R", "G", "B" };
            for (int c = 0; c < 3; c++) {
                std::string n = layers[i].name[0] ? std::string(layers[i].name) + "." + ch[c] : ch[c];
                header.channels().insert(n, Channel(FLOAT));
                names.push_back(n);
            }
        }
        if (crypto_ids) {
            const char *ch[4] = { "R", "G", "B", "A" };
            crypto.assign((size_t)w * h * 4, 0.0f);
            for (size_t i = 0; i < (size_t)w * h; i++) {
                crypto[i * 4 + 0] = crypto_ids[i];
                crypto[i * 4 + 1] = 1.0f;   /* coverage */
            }
            for (int c = 0; c < 4; c++)
                header.channels().insert(std::string("CryptoObject00.") + ch[c], Channel(FLOAT));
            if (crypto_manifest)
                header.insert("cryptomatte/0123456/manifest",
                              StringAttribute(crypto_manifest));
            header.insert("cryptomatte/0123456/name", StringAttribute("CryptoObject"));
            header.insert("cryptomatte/0123456/hash", StringAttribute("MurmurHash3_32"));
            header.insert("cryptomatte/0123456/conversion", StringAttribute("uint32_to_float32"));
        }
        OutputFile file(path, header);
        FrameBuffer fb;
        size_t li = 0;
        for (int i = 0; i < nlayers; i++) {
            for (int c = 0; c < 3; c++, li++) {
                fb.insert(names[li],
                          Slice(FLOAT, (char *)(layers[i].rgb + c), sizeof(float) * 3,
                                sizeof(float) * 3 * w));
            }
        }
        if (crypto_ids) {
            const char *ch[4] = { "R", "G", "B", "A" };
            for (int c = 0; c < 4; c++)
                fb.insert(std::string("CryptoObject00.") + ch[c],
                          Slice(FLOAT, (char *)(crypto.data() + c), sizeof(float) * 4,
                                sizeof(float) * 4 * w));
        }
        file.setFrameBuffer(fb);
        file.writePixels(h);
        return 0;
    } catch (...) {
        return -1;
    }
}

extern "C" int nora_exr_write_deep(const char *path, const float *rgb, const float *depth, int w, int h) {
    try {
        Header header(w, h);
        header.channels().insert("Z", Channel(FLOAT));
        header.channels().insert("R", Channel(FLOAT));
        header.channels().insert("G", Channel(FLOAT));
        header.channels().insert("B", Channel(FLOAT));
        header.channels().insert("A", Channel(FLOAT));
        DeepScanLineOutputFile file(path, header);
        std::vector<unsigned int> counts((size_t)w * h, 1);
        std::vector<float *> ptrs((size_t)w * h);
        std::vector<float> samples((size_t)w * h * 5);
        for (size_t i = 0; i < (size_t)w * h; i++) {
            samples[i * 5 + 0] = depth[i];
            samples[i * 5 + 1] = rgb[i * 3 + 0];
            samples[i * 5 + 2] = rgb[i * 3 + 1];
            samples[i * 5 + 3] = rgb[i * 3 + 2];
            samples[i * 5 + 4] = 1.0f;
            ptrs[i] = &samples[i * 5];
        }
        DeepFrameBuffer fb;
        fb.insertSampleCountSlice(Slice(UINT, (char *)counts.data(), sizeof(unsigned int),
                                        sizeof(unsigned int) * w));
        const char *ch[5] = { "Z", "R", "G", "B", "A" };
        for (int c = 0; c < 5; c++) {
            /* DeepSlice with per-pixel pointers offset by channel: use
             * pointer arithmetic via sampleStride trick is not available,
             * so build channel pointer arrays. */
            static thread_local std::vector<float *> chan_ptrs[5];
            chan_ptrs[c].resize((size_t)w * h);
            for (size_t i = 0; i < (size_t)w * h; i++) chan_ptrs[c][i] = &samples[i * 5 + c];
            fb.insert(ch[c], DeepSlice(FLOAT, (char *)chan_ptrs[c].data(),
                                       sizeof(float *), sizeof(float *) * w,
                                       sizeof(float)));
        }
        file.setFrameBuffer(fb);
        file.writePixels(h);
        return 0;
    } catch (...) {
        return -1;
    }
}

extern "C" int nora_exr_write_deep_samples(const char *path, const unsigned int *counts_in,
                                           const float *z, const float *rgba, int w, int h) {
    try {
        Header header(w, h);
        const char *ch[5] = { "Z", "R", "G", "B", "A" };
        for (int c = 0; c < 5; c++) header.channels().insert(ch[c], Channel(FLOAT));
        DeepScanLineOutputFile file(path, header);
        std::vector<unsigned int> counts(counts_in, counts_in + (size_t)w * h);
        size_t total = 0;
        for (size_t i = 0; i < (size_t)w * h; i++) total += counts[i];
        std::vector<float> samples(total * 5);
        for (size_t i = 0; i < total; i++) {
            samples[i * 5 + 0] = z[i];
            samples[i * 5 + 1] = rgba[i * 4 + 0];
            samples[i * 5 + 2] = rgba[i * 4 + 1];
            samples[i * 5 + 3] = rgba[i * 4 + 2];
            samples[i * 5 + 4] = rgba[i * 4 + 3];
        }
        DeepFrameBuffer fb;
        fb.insertSampleCountSlice(Slice(UINT, (char *)counts.data(), sizeof(unsigned int),
                                        sizeof(unsigned int) * w));
        static thread_local std::vector<float *> chan_ptrs[5];
        for (int c = 0; c < 5; c++) {
            chan_ptrs[c].resize((size_t)w * h);
            size_t off = 0;
            for (size_t i = 0; i < (size_t)w * h; i++) {
                chan_ptrs[c][i] = total ? &samples[off * 5 + c] : nullptr;
                off += counts[i];
            }
            fb.insert(ch[c], DeepSlice(FLOAT, (char *)chan_ptrs[c].data(),
                                       sizeof(float *), sizeof(float *) * w,
                                       sizeof(float) * 5));
        }
        file.setFrameBuffer(fb);
        file.writePixels(h);
        return 0;
    } catch (...) {
        return -1;
    }
}
