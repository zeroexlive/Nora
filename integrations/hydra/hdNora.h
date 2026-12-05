/* HdNora - Hydra render delegate for Nora.
 * Build against OpenUSD (pxr/imaging/hd) and link libnora_api.
 * Registers as a Hydra renderer plugin ("HdNoraRendererPlugin") so
 * Houdini Solaris / usdview can select Nora as the render delegate. */
#pragma once
#include <pxr/imaging/hd/renderDelegate.h>
#include <pxr/imaging/hd/renderPass.h>
#include <pxr/imaging/hd/resourceRegistry.h>
#include <pxr/base/tf/staticTokens.h>

PXR_NAMESPACE_OPEN_SCOPE

class HdNoraRenderDelegate final : public HdRenderDelegate {
public:
    HdNoraRenderDelegate();
    ~HdNoraRenderDelegate() override;
    HdRenderParam *GetRenderParam() const override;
    HdResourceRegistrySharedPtr GetResourceRegistry() const override;
    HdRenderPassSharedPtr CreateRenderPass(HdRenderIndex *index,
                                           HdRprimCollection const &collection) override;
    HdInstancer *CreateInstancer(HdSceneDelegate *delegate, SdfPath const &id) override;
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
    TfTokenVector GetSupportedRprimTypes() const override;
    TfTokenVector GetSupportedSprimTypes() const override;
    TfTokenVector GetSupportedBprimTypes() const override;
    HdRenderSettingDescriptorList GetRenderSettingDescriptors() const override;
private:
    HdResourceRegistrySharedPtr _resourceRegistry;
    std::unique_ptr<HdRenderParam> _renderParam;
};

PXR_NAMESPACE_CLOSE_SCOPE
