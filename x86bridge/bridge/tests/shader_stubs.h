// Host interfaces a shader library calls, with every method doing nothing and returning zero
// (made from the host ABI dump, build/bridge-codegen/sdk-host.json). bridge_shader_tests
// derives its fakes from these and overrides the methods it checks.
#pragma once
#include <type_traits>

struct StubIShaderShadow : IShaderShadow {
    void SetDefaultState() override {}
    void DepthFunc(ShaderDepthFunc_t) override {}
    void EnableDepthWrites(bool) override {}
    void EnableDepthTest(bool) override {}
    void EnablePolyOffset(PolygonOffsetMode_t) override {}
    void EnableStencil(bool) override {}
    void StencilFunc(ShaderStencilFunc_t) override {}
    void StencilPassOp(ShaderStencilOp_t) override {}
    void StencilFailOp(ShaderStencilOp_t) override {}
    void StencilDepthFailOp(ShaderStencilOp_t) override {}
    void StencilReference(int) override {}
    void StencilMask(int) override {}
    void StencilWriteMask(int) override {}
    void EnableColorWrites(bool) override {}
    void EnableAlphaWrites(bool) override {}
    void EnableBlending(bool) override {}
    void BlendFunc(ShaderBlendFactor_t, ShaderBlendFactor_t) override {}
    void EnableAlphaTest(bool) override {}
    void AlphaFunc(ShaderAlphaFunc_t, float) override {}
    void PolyMode(ShaderPolyModeFace_t, ShaderPolyMode_t) override {}
    void EnableCulling(bool) override {}
    void EnableConstantColor(bool) override {}
    void VertexShaderVertexFormat(unsigned int, int, int *, int) override {}
    void SetVertexShader(const char *, int) override {}
    void SetPixelShader(const char *, int) override {}
    void EnableLighting(bool) override {}
    void EnableSpecular(bool) override {}
    void EnableSRGBWrite(bool) override {}
    void EnableSRGBRead(Sampler_t, bool) override {}
    void EnableVertexBlend(bool) override {}
    void OverbrightValue(TextureStage_t, float) override {}
    void EnableTexture(Sampler_t, bool) override {}
    void EnableTexGen(TextureStage_t, bool) override {}
    void TexGen(TextureStage_t, ShaderTexGenParam_t) override {}
    void EnableCustomPixelPipe(bool) override {}
    void CustomTextureStages(int) override {}
    void CustomTextureOperation(TextureStage_t, ShaderTexChannel_t, ShaderTexOp_t, ShaderTexArg_t, ShaderTexArg_t) override {}
    void DrawFlags(unsigned int) override {}
    void EnableAlphaPipe(bool) override {}
    void EnableConstantAlpha(bool) override {}
    void EnableVertexAlpha(bool) override {}
    void EnableTextureAlpha(TextureStage_t, bool) override {}
    void EnableBlendingSeparateAlpha(bool) override {}
    void BlendFuncSeparateAlpha(ShaderBlendFactor_t, ShaderBlendFactor_t) override {}
    void FogMode(ShaderFogMode_t) override {}
    void SetDiffuseMaterialSource(ShaderMaterialSource_t) override {}
    void SetMorphFormat(MorphFormat_t) override {}
    void DisableFogGammaCorrection(bool) override {}
    void EnableAlphaToCoverage(bool) override {}
    void SetShadowDepthFiltering(Sampler_t) override {}
    void BlendOp(ShaderBlendOp_t) override {}
    void BlendOpSeparateAlpha(ShaderBlendOp_t) override {}
};

struct StubIShaderDynamicAPI : IShaderDynamicAPI {
    void SetViewports(int, const ShaderViewport_t *) override {}
    int GetViewports(ShaderViewport_t *, int) const override { return {}; }
    double CurrentTime() const override { return {}; }
    void GetLightmapDimensions(int *, int *) override {}
    MaterialFogMode_t GetSceneFogMode() override { return {}; }
    void GetSceneFogColor(unsigned char *) override {}
    void MatrixMode(MaterialMatrixMode_t) override {}
    void PushMatrix() override {}
    void PopMatrix() override {}
    void LoadMatrix(float *) override {}
    void MultMatrix(float *) override {}
    void MultMatrixLocal(float *) override {}
    void GetMatrix(MaterialMatrixMode_t, float *) override {}
    void LoadIdentity() override {}
    void LoadCameraToWorld() override {}
    void Ortho(double, double, double, double, double, double) override {}
    void PerspectiveX(double, double, double, double) override {}
    void PickMatrix(int, int, int, int) override {}
    void Rotate(float, float, float, float) override {}
    void Translate(float, float, float) override {}
    void Scale(float, float, float) override {}
    void ScaleXY(float, float) override {}
    void Color3f(float, float, float) override {}
    void Color3fv(const float *) override {}
    void Color4f(float, float, float, float) override {}
    void Color4fv(const float *) override {}
    void Color3ub(unsigned char, unsigned char, unsigned char) override {}
    void Color3ubv(const unsigned char *) override {}
    void Color4ub(unsigned char, unsigned char, unsigned char, unsigned char) override {}
    void Color4ubv(const unsigned char *) override {}
    void SetVertexShaderConstant(int, const float *, int, bool) override {}
    void SetPixelShaderConstant(int, const float *, int, bool) override {}
    void SetDefaultState() override {}
    void GetWorldSpaceCameraPosition(float *) const override {}
    int GetCurrentNumBones() const override { return {}; }
    int GetCurrentLightCombo() const override { return {}; }
    MaterialFogMode_t GetCurrentFogType() const override { return {}; }
    void SetTextureTransformDimension(TextureStage_t, int, bool) override {}
    void DisableTextureTransform(TextureStage_t) override {}
    void SetBumpEnvMatrix(TextureStage_t, float, float, float, float) override {}
    void SetVertexShaderIndex(int) override {}
    void SetPixelShaderIndex(int) override {}
    void GetBackBufferDimensions(int &, int &) const override {}
    int GetMaxLights() const override { return {}; }
    const LightDesc_t & GetLight(int) const override { static std::remove_cv_t<std::remove_reference_t<const LightDesc_t &>> v{}; return v; }
    void SetPixelShaderFogParams(int) override {}
    void SetVertexShaderStateAmbientLightCube() override {}
    void SetPixelShaderStateAmbientLightCube(int, bool) override {}
    void CommitPixelShaderLighting(int) override {}
    CMeshBuilder * GetVertexModifyBuilder() override { return {}; }
    bool InFlashlightMode() const override { return {}; }
    const FlashlightState_t & GetFlashlightState(VMatrix &) const override { static std::remove_cv_t<std::remove_reference_t<const FlashlightState_t &>> v{}; return v; }
    bool InEditorMode() const override { return {}; }
    MorphFormat_t GetBoundMorphFormat() override { return {}; }
    void BindStandardTexture(Sampler_t, StandardTextureId_t) override {}
    ITexture * GetRenderTargetEx(int) override { return {}; }
    void SetToneMappingScaleLinear(const Vector &) override {}
    const Vector & GetToneMappingScaleLinear() const override { static std::remove_cv_t<std::remove_reference_t<const Vector &>> v{}; return v; }
    float GetLightMapScaleFactor() const override { return {}; }
    void LoadBoneMatrix(int, const float *) override {}
    void PerspectiveOffCenterX(double, double, double, double, double, double, double, double) override {}
    void SetFloatRenderingParameter(int, float) override {}
    void SetIntRenderingParameter(int, int) override {}
    void SetVectorRenderingParameter(int, const Vector &) override {}
    float GetFloatRenderingParameter(int) const override { return {}; }
    int GetIntRenderingParameter(int) const override { return {}; }
    Vector GetVectorRenderingParameter(int) const override { return {}; }
    void SetStencilEnable(bool) override {}
    void SetStencilFailOperation(StencilOperation_t) override {}
    void SetStencilZFailOperation(StencilOperation_t) override {}
    void SetStencilPassOperation(StencilOperation_t) override {}
    void SetStencilCompareFunction(StencilComparisonFunction_t) override {}
    void SetStencilReferenceValue(int) override {}
    void SetStencilTestMask(uint32) override {}
    void SetStencilWriteMask(uint32) override {}
    void ClearStencilBufferRectangle(int, int, int, int, int) override {}
    void GetDXLevelDefaults(uint &, uint &) override {}
    const FlashlightState_t & GetFlashlightStateEx(VMatrix &, ITexture **) const override { static std::remove_cv_t<std::remove_reference_t<const FlashlightState_t &>> v{}; return v; }
    float GetAmbientLightCubeLuminance() override { return {}; }
    void GetDX9LightState(LightState_t *) const override {}
    int GetPixelFogCombo() override { return {}; }
    void BindStandardVertexTexture(VertexTextureSampler_t, StandardTextureId_t) override {}
    bool IsHWMorphingEnabled() const override { return {}; }
    void GetStandardTextureDimensions(int *, int *, StandardTextureId_t) override {}
    void SetBooleanVertexShaderConstant(int, const BOOL *, int, bool) override {}
    void SetIntegerVertexShaderConstant(int, const int *, int, bool) override {}
    void SetBooleanPixelShaderConstant(int, const BOOL *, int, bool) override {}
    void SetIntegerPixelShaderConstant(int, const int *, int, bool) override {}
    bool ShouldWriteDepthToDestAlpha() const override { return {}; }
    void PushDeformation(const DeformationBase_t *) override {}
    void PopDeformation() override {}
    int GetNumActiveDeformations() const override { return {}; }
    int GetPackedDeformationInformation(int, float *, int, int, int *) const override { return {}; }
    void MarkUnusedVertexFields(unsigned int, int, bool *) override {}
    void ExecuteCommandBuffer(uint8 *) override {}
    void SetStandardTextureHandle(StandardTextureId_t, ShaderAPITextureHandle_t) override {}
    void GetCurrentColorCorrection(ShaderColorCorrectionInfo_t *) override {}
    void SetPSNearAndFarZ(int) override {}
    void SetDepthFeatheringPixelShaderConstant(int, float) override {}
    int GetPixelFogCombo1(bool) override { return {}; }
};

struct StubIMaterialVar : IMaterialVar {
    ITexture * GetTextureValue() override { return {}; }
    const char * GetName() const override { return {}; }
    MaterialVarSym_t GetNameAsSymbol() const override { return {}; }
    void SetFloatValue(float) override {}
    void SetIntValue(int) override {}
    void SetStringValue(const char *) override {}
    const char * GetStringValue() const override { return {}; }
    void SetFourCCValue(IMaterialVar::FourCC, void *) override {}
    void GetFourCCValue(IMaterialVar::FourCC *, void **) override {}
    void SetVecValue(const float *, int) override {}
    void SetVecValue(float, float) override {}
    void SetVecValue(float, float, float) override {}
    void SetVecValue(float, float, float, float) override {}
    void GetLinearVecValue(float *, int) const override {}
    void SetTextureValue(ITexture *) override {}
    IMaterial * GetMaterialValue() override { return {}; }
    void SetMaterialValue(IMaterial *) override {}
    bool IsDefined() const override { return {}; }
    void SetUndefined() override {}
    void SetMatrixValue(const VMatrix &) override {}
    const VMatrix & GetMatrixValue() override { static std::remove_cv_t<std::remove_reference_t<const VMatrix &>> v{}; return v; }
    bool MatrixIsIdentity() const override { return {}; }
    void CopyFrom(IMaterialVar *) override {}
    void SetValueAutodetectType(const char *) override {}
    IMaterial * GetOwningMaterial() override { return {}; }
    void SetVecComponentValue(float, int) override {}
    int GetIntValueInternal() const override { return {}; }
    float GetFloatValueInternal() const override { return {}; }
    const float * GetVecValueInternal() const override { return {}; }
    void GetVecValueInternal(float *, int) const override {}
    int VectorSizeInternal() const override { return {}; }
};

