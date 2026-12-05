/* HdNora - Hydra render delegate for Nora.
 * Build against OpenUSD (pxr/imaging/hd); registers as the Hydra renderer
 * plugin "HdNoraRendererPlugin" (display name "Nora") so Houdini Solaris,
 * usdview, or any Hydra host can select Nora as the render delegate.
 * Mesh/camera/material/light prims are translated to a Nora scene and
 * rendered with Nora's CPU path tracer into the host's AOV buffers. */
#pragma once

#include <pxr/imaging/hd/renderDelegate.h>
#include <pxr/imaging/hd/renderPass.h>
#include <pxr/imaging/hd/resourceRegistry.h>

#include <memory>

PXR_NAMESPACE_OPEN_SCOPE

class HdNoraRenderDelegate final : public HdRenderDelegate {
public:
    HdNoraRenderDelegate();
    explicit HdNoraRenderDelegate(HdRenderSettingsMap const &settingsMap);
    ~HdNoraRenderDelegate() override;

    HdRenderParam *GetRenderParam() const override;
    HdResourceRegistrySharedPtr GetResourceRegistry() const override;
    HdRenderPassSharedPtr CreateRenderPass(
        HdRenderIndex *index, HdRprimCollection const &collection) override;
    HdInstancer *CreateInstancer(HdSceneDelegate *delegate,
                                 SdfPath const &id) override;
    void DestroyInstancer(HdInstancer *instancer) override;
    HdRprim *CreateRprim(TfToken const &typeId, SdfPath const &rprimId) override;
    void DestroyRprim(HdRprim *rprim) override;
    HdSprim *CreateSprim(TfToken const &typeId, SdfPath const &sprimId) override;
    HdSprim *CreateFallbackSprim(TfToken const &typeId) override;
    void DestroySprim(HdSprim *sprim) override;
    HdBprim *CreateBprim(TfToken const &typeId, SdfPath const &bprimId) override;
    HdBprim *CreateFallbackBprim(TfToken const &typeId) override;
    void DestroyBprim(HdBprim *bprim) override;
    void CommitResources(HdChangeTracker *tracker) override;
    TfTokenVector const &GetSupportedRprimTypes() const override;
    TfTokenVector const &GetSupportedSprimTypes() const override;
    TfTokenVector const &GetSupportedBprimTypes() const override;
    HdRenderSettingDescriptorList GetRenderSettingDescriptors() const override;
    TfToken GetMaterialBindingPurpose() const override;
    TfToken GetMaterialNetworkSelector() const override;

    struct Impl;
    Impl *GetImpl() const { return _impl.get(); }

private:
    std::unique_ptr<Impl> _impl;
};

PXR_NAMESPACE_CLOSE_SCOPE
