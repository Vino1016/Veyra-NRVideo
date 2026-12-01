#pragma once
// Veyra-AMD: motion field for frame generation that does not jump by a whole period on
// repeated patterns (glass facades, balconies). Replaces the raw FidelityFX block vectors
// (VEYRA_AMD_FLOW_PYRAMID=1). Level 0: phase correlation of 1024 px windows on the 1/8 luma
// pair (FFT); then windows of 512/256/128/64 px search only +-16/8/6/4 px around the coarser
// field; then every 8x8 block chooses between the temporal prediction (previous field, +-6 px),
// the pyramid field (+-2 px) and its own FidelityFX vector by matching cost.
// Offline reference: tools/proto_select.py (pyramid, method_mix, temporal_step).
#include "veyra/pipeline/GpuPassUtils.h"
#include <unordered_map>
#include <vector>

namespace veyra::pipeline {
// object-5 (B8): one parse for on/off switches shared with the presenter ("1" = on)
inline bool amdEnvFlag(const wchar_t* name) { wchar_t v[4]{}; return GetEnvironmentVariableW(name, v, 4) > 0 && v[0] == L'1'; }
class AmdFlowPyramid {
public:
    // prevColor/curColor: the B8G8R8A8 optical-flow input pair (fullW x fullH);
    // amdRaw: FidelityFX vectors (R16G16_SINT, gridW x gridH, 8x8 blocks).
    bool initialize(ID3D12Device* device, uint32_t fullW, uint32_t fullH, uint32_t gridW, uint32_t gridH,
                    ID3D12Resource* prevColor, ID3D12Resource* curColor, ID3D12Resource* amdRaw);
    // Inputs must be in NON_PIXEL_SHADER_RESOURCE, output() in UNORDERED_ACCESS (caller's tracker).
    void dispatch(ID3D12GraphicsCommandList* list, bool temporalValid);
    ID3D12Resource* output() const { return out_.Get(); }
    // ADVICE-4 3.1-3.3 (VEYRA_AMD_FLOW_PLANE=1): per-tile affine models over the final field and a
    // per-pixel (dx, dy) work-size motion for XeSS (bilinear within a surface). Call after
    // initialize; motion() is left in COMMON after every dispatch, planeField() in NPSR.
    bool enablePlane(uint32_t workW, uint32_t workH);   // false: no planes at all (everything it made is dropped)
    ID3D12Resource* motion() const { return motion_.Get(); }
    // the block field XeSS motion is made from: after the thin-part check when it is on
    ID3D12Resource* planeField() const { return tgMargin_ ? tgMarginTex_.Get() : thin_ ? thin_.Get() : plane_.Get(); }
    // VEYRA_AMD_THIN_UI with VEYRA_AMD_THIN_GROW: R8 block mask (one texel per 8x8 block; 1 on the object + 1 block), COMMON after dispatch
    ID3D12Resource* uiMask() const { return tgUiOn_ ? tgUi_.Get() : nullptr; }
    // VEYRA_AMD_XESS_DEPTH_OBJ (or THIN_UI): the same block mask (1 = object block, 0.75 = next to it), COMMON after dispatch
    ID3D12Resource* objectMask() const { return tgUiOn_ || tgObjOn_ ? tgUi_.Get() : nullptr; }
    // 1x1 RGBA32F, [0].x = the object confidence C (1 without memory), COMMON after dispatch; with objectMask()
    ID3D12Resource* cameraModel() const { return tgCam_.Get(); }   // 2x1 RGBA32F camera affine model (offline tool), COMMON after dispatch
    ID3D12Resource* objectConfidence() const { return objectMask() ? tgConf_.Get() : nullptr; }
    // VEYRA_AMD_ZONE_DEBUG: block zone mask (R8 per 8x8 flow block, written only with VEYRA_AMD_THIN_GROW; COMMON),
    // whether that mask is valid, and the VEYRA_AMD_CENTER_ZERO ellipse (rx, ry, feather) when on
    bool zoneDebug() const { return zoneDebug_; }
    ID3D12Resource* zoneGrid() const { return zone_.Get(); }
    bool typesOut() const { return typesOut_; }
    bool zoneGridValid() const { return zoneDebug_ && grow_; }
    bool centerZero(float out[3]) const { out[0] = center_[0]; out[1] = center_[1]; out[2] = center_[2]; return centerOn_; }
    uint32_t gridWidth() const { return gw_; }
    uint32_t gridHeight() const { return gh_; }
    uint32_t flowWidth() const { return W_; }
    uint32_t flowHeight() const { return H_; }
    bool ready() const { return ready_; }
    // diagnostics: level-0 peaks and the five search levels (R32G32_FLOAT (dy, dx)), left in NON_PIXEL_SHADER_RESOURCE
    // GPU timestamps per stage (offline tool): ticks per second of the queue; after the GPU has finished
    // a dispatch, stageMs() gives luma, phase correlation, 1024 refine, 512, 256, 128, 64, final (ms)
    bool enableProfile(uint64_t ticksPerSecond);
    std::vector<double> stageMs() const;
    std::vector<ID3D12Resource*> debugFields() const { std::vector<ID3D12Resource*> v{ f0_.Get() }; for (auto& l : levels_) v.push_back(l.field.Get()); return v; }
private:
    struct Level { uint32_t win, scale, radius, step, nx, ny; ComPtr<ID3D12Resource> field; };
    bool enablePlaneImpl(uint32_t workW, uint32_t workH);
    void dropPlane();
    const char* planeStep_ = "";   // the plane setup step, for the failure log
    ComPtr<ID3D12Resource> ufRead_; const volatile uint32_t* ufMap_ = nullptr; uint32_t ufLogged_ = 0, candLogged_ = 0; uint64_t ufLogT_ = 0;   // union-find cap counter
    void to(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES s);
    void uavBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r);
    void srv(ComputePass& p, UINT slot, ID3D12Resource* r, DXGI_FORMAT f);
    void uav(ComputePass& p, UINT slot, ID3D12Resource* r, DXGI_FORMAT f);
    ID3D12Device* device_ = nullptr;
    DescriptorStager stager_;
    uint32_t W_ = 0, H_ = 0, gw_ = 0, gh_ = 0, n0x_ = 0, n0y_ = 0;
    ComPtr<ID3D12Resource> half_[2], quarter_[2], eighth_[2];   // [0] previous, [1] current
    ComPtr<ID3D12Resource> spec_, cross_, f0_, out_, temporal_[2];
    Level levels_[5];   // refine of level 0 (1024, half res), 512, 256, 128, 64
    ComputePass luma_, down_, fft_, crossPass_, argmax_, search_, final_, planeFit_, planeExpand_;
    ComPtr<ID3D12Resource> plane_, motion_, thin_;
    // VEYRA_AMD_THIN_GROW=1: the thin part's own vector searched around the object (AmdThinGrow.hlsl,
    // variant B of tools/fast_proto.py); writes thin_, which XeSS motion is made from
    ComPtr<ID3D12Resource> tgUi_; bool tgUiOn_ = false; bool tgObjOn_ = false;
    ComPtr<ID3D12Resource> tgMem_[2], tgMemModel_, tgSums_; bool tgMemOn_ = false; float tgMemDecay_ = 0.75f, tgCentreEdge_ = 0.3f; uint32_t tgMemP_ = 0;
    float tgTex_ = 3.0f, tgGap_ = 2.0f, tgEll_[2] = { 0.25f, 0.30f };
    ComPtr<ID3D12Resource> tgCam_; bool tgGlobal_ = true;   // VEYRA_AMD_THIN_GLOBAL_BG
    ComPtr<ID3D12Resource> tgConf_; bool tgConfOn_ = false; float tgConfForce_ = -1.0f; uint32_t tgDetector_ = 1;   // VEYRA_AMD_THIN_CONF, VEYRA_AMD_THIN_DETECTOR
    ComPtr<ID3D12Resource> tgFill_[3], tgCoarse_; bool tgFillOn_ = false; float tgFillR_ = 1, tgFillD_ = 0, tgVeto_ = 4.0f;   // VEYRA_AMD_THIN_FILL, _VETO
    ComPtr<ID3D12Resource> tgOwn_; uint32_t tgSeedBg_ = 1; float tgCamRes_ = 4.0f; bool tgVecSel_ = false; uint32_t tgBgRestore_ = 0; bool typesOut_ = false; bool tgRecheck_ = false; float tgRecheckRatio_ = 0; bool tgFillCur_ = false; uint32_t tgRoi_ = 0;   // _SEED_BG, _CAM_RES, _VECSEL, _BG_RESTORE
    ComPtr<ID3D12Resource> tgPin_; bool tgPinOn_ = false; float tgPinK_ = 0.4f, tgPinMin_ = 16.0f, tgPinAgree_ = 0.0f, tgPinProj_ = 0.6f, tgBypass_ = 0.1f;   // VEYRA_AMD_THIN_PIN   // VEYRA_AMD_THIN_MEMORY
    ComPtr<ID3D12Resource> zone_; bool zoneDebug_ = false;              // VEYRA_AMD_ZONE_DEBUG
    bool obvOn_ = false, obvDump_ = false;   // VEYRA_AMD_THIN_OBV (audit 1.1), VEYRA_AMD_TEST_OBV_DUMP
    ComPtr<ID3D12Resource> blurLow_[6]; ComputePass blur_; uint32_t blurPx_ = 0; bool blurMasked_ = false; ComPtr<ID3D12Resource> motionPlain_; float edgeBlur_ = -1.0f;   // VEYRA_AMD_THIN_EDGE_BLUR   // VEYRA_AMD_PLANE_BLUR
    bool centerOn_ = false; float center_[3] = { 0.22f, 0.30f, 0.06f };  // VEYRA_AMD_CENTER_ZERO
    ComPtr<ID3D12Resource> tgMarginTex_; uint32_t tgMargin_ = 0; bool tgMarginZero_ = false;   // VEYRA_AMD_THIN_MARGIN / _ZERO
    uint32_t tgBypassCam_ = 1, tgEdgeCost_ = 0, tgFlatSearched_ = 0, tgColSearch_ = 0, tgColT_ = 20, tgTie_ = 0; bool growProf2_ = false;   // read once (object-3)
    uint32_t tgTestModel_ = 0, testMotionInf_ = 0;   // object-3 test hooks (VEYRA_AMD_TEST_MODEL, VEYRA_AMD_TEST_MOTION_INF)
    ComputePass thinGrow_; bool grow_ = false, growProf_ = false;   // VEYRA_AMD_THIN_PROF=1: timestamps inside the grow stage
    ComPtr<ID3D12Resource> tgBg_, tgCost_, tgLab_[2], tgCount_, tgMisc_, tgList_, tgModel_, tgSt_[2], tgJfa_[2], tgRnd_, tgObj_, tgBase_, tgCand_;
    float tgReach_ = 250.0f / 8.0f, tgAgree_ = 12.0f, tgAccept_ = 0.5f; uint32_t tgRounds_ = 3;
    uint32_t workW_ = 0, workH_ = 0; float planeTr_ = 0.35f;
    std::unordered_map<ID3D12Resource*, D3D12_RESOURCE_STATES> state_;
    uint32_t parity_ = 0, cstep_ = 2, trad_ = 6, cstep32_ = 2, farT_ = 800, farA_ = 300;
    bool ready_ = false;
    ComPtr<ID3D12QueryHeap> qheap_; ComPtr<ID3D12Resource> qread_; uint64_t qfreq_ = 0; UINT qn_ = 0;
    void stamp(ID3D12GraphicsCommandList* list) { if (qheap_ && qn_ < 64) list->EndQuery(qheap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qn_++); }
};
}
