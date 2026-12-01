#include "veyra/pipeline/AmdFlowPyramid.h"
#include "veyra/Log.h"
#include <algorithm>
#include <bit>
#include <cwchar>
#include <format>

namespace veyra::pipeline {
namespace {
float ub(uint32_t v) { return std::bit_cast<float>(v); }
// object-5 (B5): a value longer than the buffer reads as the default (it read as 0)
uint32_t envU(const wchar_t* name, uint32_t def) { wchar_t v[32]{}; const DWORD n = GetEnvironmentVariableW(name, v, 32); return n > 0 && n < 32 ? uint32_t(_wtoi(v)) : def; }
// object-6 (audit 1.4): a float switch; a value longer than the buffer is ignored (the default stays)
bool envF(const wchar_t* name, float& out) { wchar_t v[32]{}; const DWORD n = GetEnvironmentVariableW(name, v, 32); if (n == 0 || n >= 32) return false; out = float(_wtof(v)); return true; }
uint32_t envClamp(const wchar_t* name, uint32_t def, uint32_t lo, uint32_t hi)
{
    const uint32_t v = envU(name, def), c = std::clamp(v, lo, hi);
    if (c != v) log::warn("amd-pyr", std::format("{} = {} out of range, {} used", std::string(name, name + wcslen(name)), v, c));
    return c;
}
// object-5 (B7): test hooks exist only in a VEYRA_AMD_DIAG build, and say so in the log when set
uint32_t envTest(const wchar_t* name)
{
#ifdef VEYRA_AMD_DIAG
    const uint32_t v = envU(name, 0);
    if (v) log::warn("amd-pyr", std::format("TEST HOOK ACTIVE: {} = {} (diagnostic build only)", std::string(name, name + wcslen(name)), v));
    return v;
#else
    (void)name; return 0;
#endif
}
uint32_t gridCount(uint32_t size, uint32_t win) { return size < win ? 1 : (size - win + win / 2 - 1) / (win / 2) + 1; }
}

void AmdFlowPyramid::to(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES s)
{
    auto& cur = state_[r];
    if (cur == s) return;
    D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, cur, s };
    list->ResourceBarrier(1, &b); cur = s;
}

void AmdFlowPyramid::uavBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r)
{
    D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; b.UAV.pResource = r;
    list->ResourceBarrier(1, &b);
}

void AmdFlowPyramid::srv(ComputePass& p, UINT slot, ID3D12Resource* r, DXGI_FORMAT f)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC d{}; d.Format = f; d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; d.Texture2D.MipLevels = 1;
    stager_.stageSrv(r, &d, p.heap.Get(), slot);
}

void AmdFlowPyramid::uav(ComputePass& p, UINT slot, ID3D12Resource* r, DXGI_FORMAT f)
{
    makeUav(device_, r, f, cpuHandleOf(p, slot));
}

bool AmdFlowPyramid::initialize(ID3D12Device* device, uint32_t fullW, uint32_t fullH, uint32_t gridW, uint32_t gridH,
                                ID3D12Resource* prevColor, ID3D12Resource* curColor, ID3D12Resource* amdRaw)
{
    device_ = device; W_ = fullW; H_ = fullH; gw_ = gridW; gh_ = gridH;
    if (!prevColor || !curColor || !amdRaw) { log::error("amd-pyr", "flow pyramid: missing inputs"); return false; }
    if (W_ % 8 || H_ % 8 || W_ < 1024 || H_ < 1024) {
        log::error("amd-pyr", std::format("unsupported size {}x{} (needs a multiple of 8 and >= 1024 on both sides)", W_, H_)); return false;
    }
    // object-5 (B8): typed UAV loads of the formats the passes read back (optional D3D12 features)
    for (const DXGI_FORMAT f : { DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_SINT, DXGI_FORMAT_R32G32B32A32_FLOAT,
                                 DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R8_UNORM }) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{ f };
        if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof fs)) || !(fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD)) {
            log::error("amd-pyr", std::format("flow pyramid unavailable: no typed UAV load for DXGI format {}", int(f))); return false;
        }
    }
    if (!stager_.initialize(device, 64)) return false;
    const DXGI_FORMAT R = DXGI_FORMAT_R16_FLOAT, RG = DXGI_FORMAT_R32G32_FLOAT;
    for (int i = 0; i < 2; ++i) {
        half_[i] = makeTexture(device, W_ / 2, H_ / 2, R, true);
        quarter_[i] = makeTexture(device, W_ / 4, H_ / 4, R, true);
        eighth_[i] = makeTexture(device, W_ / 8, H_ / 8, R, true);
        temporal_[i] = makeTexture(device, gw_, gh_, RG, true);
        if (!half_[i] || !quarter_[i] || !eighth_[i] || !temporal_[i]) return false;
    }
    n0x_ = gridCount(W_, 1024); n0y_ = gridCount(H_, 1024);
    const uint32_t nw = n0x_ * n0y_;
    spec_ = makeTexture(device, 128 * nw, 256, RG, true);
    cross_ = makeTexture(device, 128 * nw, 128, RG, true);
    f0_ = makeTexture(device, n0x_, n0y_, RG, true);
    out_ = makeTexture(device, gw_, gh_, DXGI_FORMAT_R16G16_SINT, true);
    if (!spec_ || !cross_ || !f0_ || !out_) return false;
    // sample steps (speed): VEYRA_AMD_PYR_STEP for the 512/256/128 searches, VEYRA_AMD_PYR_CSTEP and
    // VEYRA_AMD_PYR_TRAD for the block costs and the temporal radius
    const uint32_t ws = envClamp(L"VEYRA_AMD_PYR_STEP", 8, 1, 64); cstep_ = envClamp(L"VEYRA_AMD_PYR_CSTEP", 4, 1, 16); cstep32_ = envClamp(L"VEYRA_AMD_PYR_CSTEP32", 4, 1, 32); trad_ = envClamp(L"VEYRA_AMD_PYR_TRAD", 2, 0, 16);
    // cost factor (x1000) a temporal / FidelityFX candidate > 4 px from the pyramid needs to win
    farT_ = envU(L"VEYRA_AMD_PYR_FAR_T", 800); farA_ = envU(L"VEYRA_AMD_PYR_FAR_A", 300);
    const uint32_t L[5][4] = { {1024, 2, 4, envClamp(L"VEYRA_AMD_PYR_STEP0", 16, 1, 128)}, {512, 4, 4, ws}, {256, 2, 4, ws}, {128, 2, 3, ws}, {64, 2, 2, envClamp(L"VEYRA_AMD_PYR_STEP64", 4, 1, 16)} };
    for (int l = 0; l < 5; ++l) {
        auto& lv = levels_[l];
        lv.win = L[l][0]; lv.scale = L[l][1]; lv.radius = L[l][2]; lv.step = L[l][3];
        lv.nx = gridCount(W_, lv.win); lv.ny = gridCount(H_, lv.win);
        lv.field = makeTexture(device, lv.nx, lv.ny, RG, true);
        if (!lv.field) return false;
    }
    for (auto* r : { half_[0].Get(), half_[1].Get(), quarter_[0].Get(), quarter_[1].Get(), eighth_[0].Get(), eighth_[1].Get(),
                     temporal_[0].Get(), temporal_[1].Get(), spec_.Get(), cross_.Get(), f0_.Get() })
        state_[r] = D3D12_RESOURCE_STATE_COMMON;
    for (auto& lv : levels_) state_[lv.field.Get()] = D3D12_RESOURCE_STATE_COMMON;

    std::vector<uint8_t> cs;
    if (!luma_.loadShader("AmdPyrLuma.dxil", cs) || !luma_.create(device, cs, 4, 2, 2)) return false;
    if (!down_.loadShader("AmdPyrDown.dxil", cs) || !down_.create(device, cs, 8, 2, 2)) return false;
    if (!fft_.loadShader("AmdPhaseFft.dxil", cs) || !fft_.create(device, cs, 4, 2, 2)) return false;
    if (!crossPass_.loadShader("AmdPhaseCross.dxil", cs) || !crossPass_.create(device, cs, 2, 1, 1)) return false;
    if (!argmax_.loadShader("AmdPhaseArgmax.dxil", cs) || !argmax_.create(device, cs, 2, 1, 1)) return false;
    if (!search_.loadShader("AmdWinSearch.dxil", cs) || !search_.create(device, cs, 20, 3, 1, 16)) return false;
    if (!final_.loadShader("AmdFlowFinal.dxil", cs) || !final_.create(device, cs, 14, 5, 2, 16)) return false;

    srv(luma_, 0, prevColor, DXGI_FORMAT_B8G8R8A8_UNORM); srv(luma_, 1, curColor, DXGI_FORMAT_B8G8R8A8_UNORM);
    uav(luma_, 2, half_[0].Get(), R); uav(luma_, 3, half_[1].Get(), R);
    srv(down_, 0, half_[0].Get(), R); srv(down_, 1, half_[1].Get(), R); uav(down_, 2, quarter_[0].Get(), R); uav(down_, 3, quarter_[1].Get(), R);
    srv(down_, 4, quarter_[0].Get(), R); srv(down_, 5, quarter_[1].Get(), R); uav(down_, 6, eighth_[0].Get(), R); uav(down_, 7, eighth_[1].Get(), R);
    srv(fft_, 0, eighth_[1].Get(), R); srv(fft_, 1, eighth_[0].Get(), R); uav(fft_, 2, spec_.Get(), RG); uav(fft_, 3, cross_.Get(), RG);
    srv(crossPass_, 0, spec_.Get(), RG); uav(crossPass_, 1, cross_.Get(), RG);
    srv(argmax_, 0, cross_.Get(), RG); uav(argmax_, 1, f0_.Get(), RG);
    for (int l = 0; l < 5; ++l) {
        const UINT b = l * 4;
        ID3D12Resource* c = levels_[l].scale == 4 ? quarter_[1].Get() : half_[1].Get();
        ID3D12Resource* p = levels_[l].scale == 4 ? quarter_[0].Get() : half_[0].Get();
        srv(search_, b, c, R); srv(search_, b + 1, p, R);
        srv(search_, b + 2, l == 0 ? f0_.Get() : levels_[l - 1].field.Get(), RG);
        uav(search_, b + 3, levels_[l].field.Get(), RG);
    }
    for (int q = 0; q < 2; ++q) {
        const UINT b = q * 7;
        srv(final_, b, half_[1].Get(), R); srv(final_, b + 1, half_[0].Get(), R);
        srv(final_, b + 2, levels_[4].field.Get(), RG); srv(final_, b + 3, temporal_[q ^ 1].Get(), RG);
        srv(final_, b + 4, amdRaw, DXGI_FORMAT_R16G16_SINT);
        uav(final_, b + 5, out_.Get(), DXGI_FORMAT_R16G16_SINT); uav(final_, b + 6, temporal_[q].Get(), RG);
    }
    ready_ = true;
    log::info("amd-pyr", std::format("flow pyramid ready {}x{} grid {}x{} level0 windows {}x{} search step {} cost step {}/{} temporal radius {}", W_, H_, gw_, gh_, n0x_, n0y_, ws, cstep_, cstep32_, trad_));
    return true;
}

bool AmdFlowPyramid::enableProfile(uint64_t ticksPerSecond)
{
    D3D12_QUERY_HEAP_DESC qd{}; qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; qd.Count = 64;
    if (FAILED(device_->CreateQueryHeap(&qd, IID_PPV_ARGS(&qheap_)))) return false;
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = 64 * 8; rd.Height = 1; rd.DepthOrArraySize = 1;
    rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&qread_)))) return false;
    qfreq_ = ticksPerSecond; return true;
}

std::vector<double> AmdFlowPyramid::stageMs() const
{
    std::vector<double> out;
    if (!qread_ || qn_ < 2) return out;
    uint64_t* t = nullptr; D3D12_RANGE r{ 0, 64 * 8 };
    if (FAILED(qread_->Map(0, &r, reinterpret_cast<void**>(&t)))) return out;
    for (UINT i = 1; i < qn_; ++i) out.push_back(double(t[i] - t[i - 1]) * 1000.0 / double(qfreq_));
    D3D12_RANGE none{ 0, 0 }; qread_->Unmap(0, &none);
    return out;
}

// object-2: a failure anywhere in the plane setup drops everything it made, so dispatch and EnhanceGraph see no planes
// (plane_ / motion_ null) and the pyramid field goes on through Veyra's own path. VEYRA_AMD_TEST_PLANE_FAIL=<1..4> (test only)
// fails on purpose after that step: 1 plane textures, 2 plane shaders, 3 thin grow, 4 plane blur.
bool AmdFlowPyramid::enablePlane(uint32_t workW, uint32_t workH)
{
    planeStep_ = "start";
    if (enablePlaneImpl(workW, workH)) return true;
    log::error("amd-pyr", std::format("flow planes off: setup failed at {}; the pyramid field goes on without planes", planeStep_));
    dropPlane();
    return false;
}

void AmdFlowPyramid::dropPlane()
{
    ComPtr<ID3D12Resource>* all[] = { &plane_, &motion_, &thin_, &zone_, &tgUi_, &tgMem_[0], &tgMem_[1], &tgMemModel_, &tgSums_, &tgCam_, &tgConf_,
        &tgFill_[0], &tgFill_[1], &tgFill_[2], &tgCoarse_, &tgOwn_, &tgPin_, &blurLow_[0], &blurLow_[1], &blurLow_[2], &blurLow_[3], &blurLow_[4], &blurLow_[5], &motionPlain_,
        &tgMarginTex_, &tgBg_, &tgCost_, &tgLab_[0], &tgLab_[1], &tgCount_, &tgMisc_, &tgList_, &tgModel_, &tgSt_[0], &tgSt_[1], &tgJfa_[0], &tgJfa_[1],
        &tgRnd_, &tgObj_, &tgBase_, &tgCand_, &ufRead_ };
    for (auto* r : all) { if (*r) state_.erase(r->Get()); r->Reset(); }
    ufMap_ = nullptr;
    planeFit_ = ComputePass{}; planeExpand_ = ComputePass{}; thinGrow_ = ComputePass{}; blur_ = ComputePass{};
    grow_ = growProf_ = false; blurPx_ = 0; blurMasked_ = false; tgUiOn_ = tgObjOn_ = false; zoneDebug_ = false; typesOut_ = false;
    centerOn_ = false; tgMargin_ = 0; workW_ = workH_ = 0;
}

bool AmdFlowPyramid::enablePlaneImpl(uint32_t workW, uint32_t workH)
{
    const uint32_t testFail = envTest(L"VEYRA_AMD_TEST_PLANE_FAIL");
    testMotionInf_ = envTest(L"VEYRA_AMD_TEST_MOTION_INF");   // object-3 test only: AmdPlaneExpand writes inf on every 16th column
    if (!ready_ || !workW || !workH) return false;
    workW_ = workW; workH_ = workH;
    { float f_ = 0; if (envF(L"VEYRA_AMD_PLANE_TR", f_)) planeTr_ = f_; }
    // VEYRA_AMD_CENTER_ZERO=rx,ry[,feather] (off by default): zero XeSS motion in the centre ellipse (half axes as
    // fractions of the frame, default 0.22,0.30), smooth rise to the plane field over feather (frame widths, 0.06)
    if (wchar_t v[64]{}; GetEnvironmentVariableW(L"VEYRA_AMD_CENTER_ZERO", v, 64) > 0) {
        float a = 0, b = 0, f = 0; const int n = swscanf_s(v, L"%f,%f,%f", &a, &b, &f);
        centerOn_ = true; if (n >= 2 && a > 0 && b > 0) { center_[0] = a; center_[1] = b; } if (n >= 3 && f > 0) center_[2] = f;
        log::info("amd-pyr", std::format("centre zero ellipse on: rx {} ry {} feather {}", center_[0], center_[1], center_[2]));
    }
    // VEYRA_AMD_ZONE_DEBUG=1 (off by default): the zone treated as the object is tinted on screen (AmdZoneTint)
    if (wchar_t v[8]{}; GetEnvironmentVariableW(L"VEYRA_AMD_ZONE_DEBUG", v, 8) > 0 && v[0] == L'1') {
        zoneDebug_ = true; log::info("amd-pyr", "zone debug tint on");
    }
    planeStep_ = "plane textures";
    zone_ = makeTexture(device_, gw_, gh_, DXGI_FORMAT_R8_UNORM, true);
    if (!zone_) return false;
    state_[zone_.Get()] = D3D12_RESOURCE_STATE_COMMON;
    const DXGI_FORMAT RG = DXGI_FORMAT_R32G32_FLOAT, R = DXGI_FORMAT_R16_FLOAT;
    plane_ = makeTexture(device_, gw_, gh_, RG, true);
    motion_ = makeTexture(device_, workW_, workH_, DXGI_FORMAT_R16G16_FLOAT, true);
    if (!plane_ || !motion_) return false;
    state_[plane_.Get()] = D3D12_RESOURCE_STATE_COMMON; state_[motion_.Get()] = D3D12_RESOURCE_STATE_COMMON;
    if (testFail == 1) return false;
    planeStep_ = "plane shaders";
    std::vector<uint8_t> cs;
    if (!planeFit_.loadShader("AmdPlaneFit.dxil", cs) || !planeFit_.create(device_, cs, 10, 4, 1, 12)) return false;
    if (!planeExpand_.loadShader("AmdPlaneExpand.dxil", cs) || !planeExpand_.create(device_, cs, 4, 1, 1, 12)) return false;
    for (int q = 0; q < 2; ++q) {
        const UINT b = q * 5;
        srv(planeFit_, b, half_[1].Get(), R); srv(planeFit_, b + 1, half_[0].Get(), R);
        srv(planeFit_, b + 2, temporal_[q].Get(), RG); srv(planeFit_, b + 3, levels_[4].field.Get(), RG);
        uav(planeFit_, b + 4, plane_.Get(), RG);
    }
    // VEYRA_AMD_THIN_GROW=1 (off by default): the thin part's own vector searched around the object it
    // belongs to (AmdThinGrow.hlsl).
    // VEYRA_AMD_THIN_AGREE (px, 12), VEYRA_AMD_THIN_REACH (px, 250), VEYRA_AMD_THIN_ROUNDS (3), VEYRA_AMD_THIN_ACCEPT (0.5); AGREE 0 = off
    if (testFail == 2) return false;
    if (wchar_t v[8]{}; GetEnvironmentVariableW(L"VEYRA_AMD_THIN_GROW", v, 8) > 0 && v[0] == L'1') {
        planeStep_ = "thin grow";
        if (uint64_t(gw_) * gh_ >= (1u << 17)) { log::error("amd-pyr", std::format("thin grow: grid {}x{} too large", gw_, gh_)); return false; }
        if (float f_ = 0; envF(L"VEYRA_AMD_THIN_AGREE", f_)) tgAgree_ = f_;
        if (float f_ = 0; envF(L"VEYRA_AMD_THIN_REACH", f_)) tgReach_ = f_ / 8.0f;
        if (float f_ = 0; envF(L"VEYRA_AMD_THIN_ACCEPT", f_)) tgAccept_ = f_;
        tgRounds_ = envClamp(L"VEYRA_AMD_THIN_ROUNDS", 3, 1, 8);
        if (tgAgree_ <= 0.0f) tgAgree_ = 1e9f;   // VEYRA_AMD_THIN_AGREE=0: no agreement check (variant A)
        const DXGI_FORMAT F4 = DXGI_FORMAT_R32G32B32A32_FLOAT, U1 = DXGI_FORMAT_R32_UINT, I2 = DXGI_FORMAT_R16G16_SINT;
        const uint32_t cw = (gw_ + 7) / 8, ch = (gh_ + 7) / 8;
        thin_ = makeTexture(device_, gw_, gh_, RG, true);
        tgBg_ = makeTexture(device_, cw, ch, F4, true); tgCost_ = makeTexture(device_, gw_, gh_, F4, true);
        tgCount_ = makeTexture(device_, gw_, gh_, U1, true); tgMisc_ = makeTexture(device_, 8, 1, U1, true);
        tgList_ = makeTexture(device_, 4096, 1, U1, true); tgModel_ = makeTexture(device_, 2, 1, F4, true);
        tgRnd_ = makeTexture(device_, gw_, gh_, F4, true); tgObj_ = makeTexture(device_, gw_, gh_, F4, true);
        tgBase_ = makeTexture(device_, gw_, gh_, RG, true); tgCand_ = makeTexture(device_, 16384, 1, U1, true);
        for (int i = 0; i < 2; ++i) {
            tgLab_[i] = makeTexture(device_, gw_, gh_, U1, true); tgSt_[i] = makeTexture(device_, gw_, gh_, F4, true);
            tgJfa_[i] = makeTexture(device_, gw_, gh_, U1, true);
        }
        ID3D12Resource* scratch[] = { tgBg_.Get(), tgCost_.Get(), tgLab_[0].Get(), tgLab_[1].Get(), tgCount_.Get(), tgMisc_.Get(), tgList_.Get(),
                                      tgModel_.Get(), tgSt_[0].Get(), tgSt_[1].Get(), tgJfa_[0].Get(), tgJfa_[1].Get(), tgRnd_.Get(), tgObj_.Get(), tgBase_.Get(), tgCand_.Get() };
        for (auto* r : scratch) if (!r) return false;
        if (!thin_ || !thinGrow_.loadShader("AmdThinGrow.dxil", cs) || !thinGrow_.create(device_, cs, 38, 5, 33, 60, 0, true)) return false;
        state_[thin_.Get()] = D3D12_RESOURCE_STATE_COMMON;
        for (auto* r : scratch) state_[r] = D3D12_RESOURCE_STATE_COMMON;
        srv(thinGrow_, 0, half_[1].Get(), R); srv(thinGrow_, 1, half_[0].Get(), R);
        srv(thinGrow_, 2, quarter_[1].Get(), R); srv(thinGrow_, 3, quarter_[0].Get(), R); srv(thinGrow_, 4, plane_.Get(), RG);
        uav(thinGrow_, 5, out_.Get(), I2);
        const DXGI_FORMAT fm[15] = { F4, F4, U1, U1, U1, U1, U1, F4, F4, F4, U1, U1, F4, F4, RG };
        for (UINT i = 0; i < 15; ++i) uav(thinGrow_, 6 + i, scratch[i], fm[i]);
        uav(thinGrow_, 21, thin_.Get(), RG); uav(thinGrow_, 22, tgCand_.Get(), U1);
        // VEYRA_AMD_THIN_UI=1 (off by default): the object's blocks (+1 block) as a block mask (R8, one texel
        // per 8x8 block) for the local protection by the source frame (EffectExclusion dynamicMask, cell 8)
        tgUi_ = makeTexture(device_, gw_, gh_, DXGI_FORMAT_R8_UNORM, true);
        if (!tgUi_) return false;
        state_[tgUi_.Get()] = D3D12_RESOURCE_STATE_COMMON;
        uav(thinGrow_, 23, tgUi_.Get(), DXGI_FORMAT_R8_UNORM);
        // VEYRA_AMD_THIN_MARGIN=<blocks> (0 = off): the object's vector carried that many blocks around it, then a
        // 2-block blend to the plane field (999: the object model for every block, a mechanism check)
        tgMargin_ = envU(L"VEYRA_AMD_THIN_MARGIN", 0); if (tgMargin_ > 30 && tgMargin_ != 999) tgMargin_ = envClamp(L"VEYRA_AMD_THIN_MARGIN", 0, 0, 30);   // 999: a mechanism check
        tgMarginZero_ = envU(L"VEYRA_AMD_THIN_MARGIN_ZERO", 0) != 0;   // the zone takes a flat zero, not the object's vectors
        tgMarginTex_ = makeTexture(device_, gw_, gh_, RG, true);
        if (!tgMarginTex_) return false;
        state_[tgMarginTex_.Get()] = D3D12_RESOURCE_STATE_COMMON;
        uav(thinGrow_, 24, tgMarginTex_.Get(), RG);
        if (tgMargin_) log::info("amd-pyr", std::format("thin grow margin {} blocks{}", tgMargin_, tgMarginZero_ ? ", flat zero in the zone" : ""));
        uav(thinGrow_, 25, zone_.Get(), DXGI_FORMAT_R8_UNORM);
        // VEYRA_AMD_THIN_MEMORY=1 (off by default): the object block memory with decay, moved by the object's motion, and the
        // choice of the object part weighted to the frame centre and to the remembered object
        tgMemOn_ = envU(L"VEYRA_AMD_THIN_MEMORY", 0) != 0;
        if (float f_ = 0; envF(L"VEYRA_AMD_THIN_MEMORY_DECAY", f_)) tgMemDecay_ = f_;
        if (float f_ = 0; envF(L"VEYRA_AMD_THIN_CENTER_EDGE", f_)) tgCentreEdge_ = f_;
        tgMem_[0] = makeTexture(device_, gw_, gh_, DXGI_FORMAT_R32_FLOAT, true); tgMem_[1] = makeTexture(device_, gw_, gh_, DXGI_FORMAT_R32_FLOAT, true);
        tgMemModel_ = makeTexture(device_, 2, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, true);
        tgSums_ = makeTexture(device_, gw_ * 4, gh_, DXGI_FORMAT_R32_UINT, true);
        // with memory: seed texture floor (mean luma step, 0..255; 0 = off), seed gap (cost(bg) >= 2 cost(own) + gap), centre ellipse
        if (float f_ = 0; envF(L"VEYRA_AMD_THIN_TEX", f_)) tgTex_ = f_;
        if (float f_ = 0; envF(L"VEYRA_AMD_THIN_GAP", f_)) tgGap_ = f_;
        if (wchar_t t[32]{}; GetEnvironmentVariableW(L"VEYRA_AMD_THIN_CENTER_ELLIPSE", t, 32) > 0) {
            float rx = 0, ry = 0; if (swscanf_s(t, L"%f,%f", &rx, &ry) >= 1) { tgEll_[0] = rx; tgEll_[1] = ry > 0 ? ry : rx; }
        }
        if (!tgMem_[0] || !tgMem_[1] || !tgMemModel_ || !tgSums_) return false;
        for (auto* r : { tgMem_[0].Get(), tgMem_[1].Get(), tgMemModel_.Get(), tgSums_.Get() }) state_[r] = D3D12_RESOURCE_STATE_COMMON;
        uav(thinGrow_, 26, tgMem_[0].Get(), DXGI_FORMAT_R32_FLOAT); uav(thinGrow_, 27, tgMem_[1].Get(), DXGI_FORMAT_R32_FLOAT);
        uav(thinGrow_, 28, tgMemModel_.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT); uav(thinGrow_, 29, tgSums_.Get(), DXGI_FORMAT_R32_UINT);
        // with memory: the seed's background from the camera affine model (VEYRA_AMD_THIN_GLOBAL_BG, 1; 0 = the 41x41 block median)
        tgGlobal_ = envU(L"VEYRA_AMD_THIN_GLOBAL_BG", 1) != 0;
        tgCam_ = makeTexture(device_, 2, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, true);
        if (!tgCam_) return false;
        state_[tgCam_.Get()] = D3D12_RESOURCE_STATE_COMMON;
        uav(thinGrow_, 30, tgCam_.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT);
        // the object confidence C (VEYRA_AMD_THIN_CONF, 1 with memory; 0 = C always 1); VEYRA_AMD_THIN_CONF_FORCE=<0..1> for tests
        tgConfOn_ = tgMemOn_ && envU(L"VEYRA_AMD_THIN_CONF", 1) != 0;
        tgDetector_ = envU(L"VEYRA_AMD_THIN_DETECTOR", 1);   // 2: two hypotheses (stays on screen vs camera model), with memory
        if (tgMemOn_ && tgDetector_ == 2) log::info("amd-pyr", "thin grow seed: two hypotheses (stays on screen vs the camera model)");
        if (float f_ = 0; envF(L"VEYRA_AMD_THIN_CONF_FORCE", f_)) tgConfForce_ = f_;
        tgConf_ = makeTexture(device_, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, true);
        if (!tgConf_) return false;
        state_[tgConf_.Get()] = D3D12_RESOURCE_STATE_COMMON;
        uav(thinGrow_, 31, tgConf_.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT);
        // the object mask filled (closing + enclosed holes) and cut to one part (VEYRA_AMD_THIN_FILL=1 with memory; 0 = off)
        tgFillOn_ = tgMemOn_ && envU(L"VEYRA_AMD_THIN_FILL", 1) != 0;
        tgFillD_ = float(envClamp(L"VEYRA_AMD_THIN_FILL_D", 48, 0, 128));
        tgFillCur_ = envU(L"VEYRA_AMD_THIN_FILL_CUR", 0) != 0;   // fill from this frame's object only, memory after
        tgRoi_ = envU(L"VEYRA_AMD_THIN_ROI", 0);   // budget: seeds and the 41x41 median only around the last object (or the centre)
        if (tgRoi_) log::info("amd-pyr", std::format("thin grow seed ROI: the last object box + {} blocks (C > 0.5), else the centre", tgRoi_));   // > 0: enclosed holes, memory before (mode 1); 0: edge flood, memory after
        tgFillR_ = float(envClamp(L"VEYRA_AMD_THIN_FILL_R", tgFillD_ > 0 ? 2 : 1, 0, 8));
        if (float f_ = 0; envF(L"VEYRA_AMD_THIN_VETO", f_)) tgVeto_ = f_;
        tgCoarse_ = makeTexture(device_, (gw_ + 3) / 4, (gh_ + 3) / 4, DXGI_FORMAT_R32_FLOAT, true);
        if (!tgCoarse_) return false;
        state_[tgCoarse_.Get()] = D3D12_RESOURCE_STATE_COMMON;
        uav(thinGrow_, 35, tgCoarse_.Get(), DXGI_FORMAT_R32_FLOAT);
        // VEYRA_AMD_THIN_SEED_BG (0 41x41, 1 camera model, 2 either, 3 camera while its residual < _CAM_RES px) and
        // VEYRA_AMD_THIN_VECSEL=1 (with memory): object vectors chosen by cost, the object model refitted on them
        tgSeedBg_ = envU(L"VEYRA_AMD_THIN_SEED_BG", 2);
        if (float f_ = 0; envF(L"VEYRA_AMD_THIN_CAM_RES", f_)) tgCamRes_ = f_;
        tgVecSel_ = tgMemOn_ && envU(L"VEYRA_AMD_THIN_VECSEL", 1) != 0;
        typesOut_ = GetEnvironmentVariableW(L"VEYRA_TYPES_OUT", nullptr, 0) > 0;
        if (float f_ = 0; envF(L"VEYRA_AMD_THIN_RECHECK", f_)) tgRecheckRatio_ = f_;   // 1 = the camera merely better, 0.7 = clearly
        tgRecheck_ = tgMemOn_ && tgVecSel_ && tgRecheckRatio_ > 0;
        if (tgRecheck_) log::info("amd-pyr", "thin grow recheck: remembered / filled patterned blocks the camera explains better leave the mask");   // offline tool: block types into the zone texture
        tgBgRestore_ = tgMemOn_ ? envClamp(L"VEYRA_AMD_THIN_BG_RESTORE", 0, 0, 32) : 0;   // blocks; 0 = off
        if (tgBgRestore_) log::info("amd-pyr", std::format("thin grow background restored within {} blocks of the object (camera model, C >= 0.45)", tgBgRestore_));
        tgOwn_ = makeTexture(device_, gw_, gh_, DXGI_FORMAT_R32G32B32A32_FLOAT, true);
        if (!tgOwn_) return false;
        state_[tgOwn_.Get()] = D3D12_RESOURCE_STATE_COMMON;
        uav(thinGrow_, 36, tgOwn_.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT);
        // VEYRA_AMD_THIN_PIN=1 (with memory and vector choice): the object must be pinned to the screen
        tgPinOn_ = tgMemOn_ && tgVecSel_ && envU(L"VEYRA_AMD_THIN_PIN", 1) != 0;
        if (float f_ = 0; envF(L"VEYRA_AMD_THIN_PIN_K", f_)) tgPinK_ = f_;
        if (float f_ = 0; envF(L"VEYRA_AMD_THIN_PIN_MIN", f_)) tgPinMin_ = f_;
        if (float f_ = 0; envF(L"VEYRA_AMD_THIN_PIN_AGREE", f_)) tgPinAgree_ = f_;
        if (float f_ = 0; envF(L"VEYRA_AMD_THIN_BYPASS", f_)) tgBypass_ = f_;   // growth agreement bypass: cost ratio
        if (float f_ = 0; envF(L"VEYRA_AMD_THIN_PIN_PROJ", f_)) tgPinProj_ = f_;   // default 0.6; 0 = the scalar form
        tgPin_ = makeTexture(device_, gw_, gh_, DXGI_FORMAT_R32_FLOAT, true);
        if (!tgPin_) return false;
        state_[tgPin_.Get()] = D3D12_RESOURCE_STATE_COMMON;
        uav(thinGrow_, 37, tgPin_.Get(), DXGI_FORMAT_R32_FLOAT);
        if (tgPinOn_) log::info("amd-pyr", std::format("thin grow pinned to the screen: {}, camera >= {} px", tgPinProj_ > 0 ? std::format("v along the camera <= {} x camera", tgPinProj_) : std::format("|v| <= {} x camera", tgPinK_), tgPinMin_));
        if (tgMemOn_) log::info("amd-pyr", std::format("thin grow seed background {} (camera residual limit {} px), vectors chosen by cost {}", tgSeedBg_, tgCamRes_, tgVecSel_ ? "on" : "off"));
        for (auto& t : tgFill_) { t = makeTexture(device_, gw_, gh_, DXGI_FORMAT_R32_FLOAT, true); if (!t) return false; state_[t.Get()] = D3D12_RESOURCE_STATE_COMMON; }
        uav(thinGrow_, 32, tgFill_[0].Get(), DXGI_FORMAT_R32_FLOAT); uav(thinGrow_, 33, tgFill_[1].Get(), DXGI_FORMAT_R32_FLOAT); uav(thinGrow_, 34, tgFill_[2].Get(), DXGI_FORMAT_R32_FLOAT);
        if (tgFillOn_) log::info("amd-pyr", std::format("thin grow fill on: closing {} blocks, {}, one part, background veto {}", tgFillR_,
            tgFillD_ > 0 ? std::format("holes enclosed within {} blocks, memory before the fill", tgFillD_) : std::string("holes unreachable from the frame edge, memory after the fill"), tgVeto_));
        if (tgConfOn_ || tgConfForce_ >= 0) log::info("amd-pyr", std::format("thin grow object confidence on{}", tgConfForce_ >= 0 ? std::format(" (forced {})", tgConfForce_) : std::string()));
        if (tgMemOn_) log::info("amd-pyr", std::format("thin grow memory on: decay {}, centre weight at the edge {}, seed texture >= {}, seed gap {}, centre ellipse {}x{}, background {}",
            tgMemDecay_, tgCentreEdge_, tgTex_, tgGap_, tgEll_[0], tgEll_[1], tgGlobal_ ? "camera affine model" : "41x41 block median"));
        if (wchar_t u[8]{}; GetEnvironmentVariableW(L"VEYRA_AMD_THIN_UI", u, 8) > 0 && u[0] == L'1') {
            tgUiOn_ = true; log::info("amd-pyr", "thin grow UI mask on: object blocks + 1 block, source frame through the local protection");
        }
        // VEYRA_AMD_XESS_DEPTH_OBJ=1 (off by default): the same block mask, for the XeSS depth (exact object blocks near)
        if (amdEnvFlag(L"VEYRA_AMD_XESS_DEPTH_OBJ")) { tgObjOn_ = true;   /* object-5 (B8): parsed as in VideoPresenter */ log::info("amd-pyr", "thin grow object mask on for the XeSS depth"); }
        // object-2 diagnostics: union-find loop caps hit (AmdThinGrow blobList[4095]), read back for the log
        {
            D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = 256; rd.Height = 1; rd.DepthOrArraySize = 1;
            rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            void* p = nullptr; const D3D12_RANGE all{ 0, 28 };
            if (SUCCEEDED(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&ufRead_))) &&
                SUCCEEDED(ufRead_->Map(0, &all, &p))) ufMap_ = static_cast<const volatile uint32_t*>(p);
            else ufRead_.Reset();
        }
        if (testFail == 3) return false;
        // object-3 (audit 1.4): the per-run options read once
        tgBypassCam_ = envU(L"VEYRA_AMD_THIN_BYPASS_CAM", 1); tgEdgeCost_ = envU(L"VEYRA_AMD_THIN_EDGECOST", 0); tgFlatSearched_ = envU(L"VEYRA_AMD_THIN_FLAT_SEARCHED", 0);
        tgTestModel_ = envTest(L"VEYRA_AMD_TEST_MODEL");   // test only
        tgColSearch_ = envU(L"VEYRA_AMD_THIN_COLSEARCH", 0); tgColT_ = envU(L"VEYRA_AMD_THIN_COL_T", 20); tgTie_ = envU(L"VEYRA_AMD_THIN_TIE", 0);
        grow_ = true; growProf_ = envU(L"VEYRA_AMD_THIN_PROF", 0) != 0; growProf2_ = envU(L"VEYRA_AMD_THIN_PROF", 0) == 2;
        log::info("amd-pyr", std::format("thin grow on: agree {} px, reach {} px, rounds {}, accept {}", tgAgree_, tgReach_ * 8.0f, tgRounds_, tgAccept_));
    }
    // VEYRA_AMD_PLANE_BLUR=<px> (off by default): the per-pixel XeSS motion blurred everywhere (AmdMotionBlur.hlsl)
    blurPx_ = envClamp(L"VEYRA_AMD_PLANE_BLUR", 0, 0, 128);   // object-6 (audit 1.4)
    planeStep_ = "plane blur";
    if (testFail == 4) return false;
    if (blurPx_) {
        const uint32_t lw = (workW_ + 3) / 4, lh = (workH_ + 3) / 4;
        // with VEYRA_AMD_XESS_DEPTH_OBJ (thin grow): the object's blocks keep their vectors, the blur works outside them
        blurMasked_ = tgObjOn_ && tgUi_;
        const DXGI_FORMAT F4 = DXGI_FORMAT_R32G32B32A32_FLOAT;
        blurLow_[0] = makeTexture(device_, lw, lh, RG, true); blurLow_[1] = makeTexture(device_, lw, lh, RG, true);
        blurLow_[2] = makeTexture(device_, lw, lh, F4, true); blurLow_[3] = makeTexture(device_, lw, lh, F4, true);
        blurLow_[4] = makeTexture(device_, lw, lh, RG, true); blurLow_[5] = makeTexture(device_, lw, lh, RG, true);
        if (!blurLow_[0] || !blurLow_[1] || !blurLow_[2] || !blurLow_[3] || !blurLow_[4] || !blurLow_[5] || !blur_.loadShader("AmdMotionBlur.dxil", cs) || !blur_.create(device_, cs, 11, 1, 10, 20)) return false;
        obvOn_ = blurMasked_ && envU(L"VEYRA_AMD_THIN_OBV", 0) != 0; obvDump_ = envTest(L"VEYRA_AMD_TEST_OBV_DUMP") != 0;   // audit 1.1 (off) / test
        if (obvOn_) log::info("amd-pyr", "plane blur: the edge ramp's object vector from the direct sum of the object's vectors (VEYRA_AMD_THIN_OBV)");
        for (auto& t : blurLow_) state_[t.Get()] = D3D12_RESOURCE_STATE_COMMON;
        if (blurMasked_) srv(blur_, 0, tgUi_.Get(), DXGI_FORMAT_R8_UNORM); else srv(blur_, 0, blurLow_[1].Get(), RG);
        uav(blur_, 1, motion_.Get(), DXGI_FORMAT_R16G16_FLOAT); uav(blur_, 2, blurLow_[0].Get(), RG); uav(blur_, 3, blurLow_[1].Get(), RG);
        uav(blur_, 4, blurLow_[2].Get(), F4); uav(blur_, 5, blurLow_[3].Get(), F4);
        uav(blur_, 6, blurMasked_ ? tgConf_.Get() : blurLow_[3].Get(), F4);   // the object confidence C (masked only)
        if (blurMasked_) {
            // masked: the plane field (no thin grow), expanded inline in the blur's stage 0 (the plain blur's input; C = 0
            // equals PLANE_BLUR alone)
        }
        uav(blur_, 7, motion_.Get(), DXGI_FORMAT_R16G16_FLOAT);
        uav(blur_, 8, blurMasked_ ? plane_.Get() : blurLow_[0].Get(), blurMasked_ ? RG : RG);
        uav(blur_, 9, blurLow_[4].Get(), RG); uav(blur_, 10, blurLow_[5].Get(), RG);
        if (float f_ = 0; blurMasked_ && envF(L"VEYRA_AMD_THIN_EDGE_BLUR", f_)) {
            edgeBlur_ = f_;
            if (edgeBlur_ > 80.0f) { log::warn("amd-pyr", std::format("VEYRA_AMD_THIN_EDGE_BLUR {} px too wide (the stage-3 cache needs <= 80), 80 used", edgeBlur_)); edgeBlur_ = 80.0f; }   // B5
            log::info("amd-pyr", std::format("plane blur object edge ramp {} px", edgeBlur_));
        }
        log::info("amd-pyr", std::format("plane blur on: {} px (Gaussian at 1/4 size, radius {} quarter px){}", blurPx_, std::max(1u, blurPx_ / 4),
            blurMasked_ ? ", outside the object zone (object blocks keep their vectors)" : ""));
    }
    srv(planeExpand_, 0, planeField(), RG); uav(planeExpand_, 1, motion_.Get(), DXGI_FORMAT_R16G16_FLOAT);
    log::info("amd-pyr", std::format("plane models on: tiles 16x16 blocks, residual threshold {}, XeSS motion {}x{}", planeTr_, workW_, workH_));
    return true;
}

void AmdFlowPyramid::dispatch(ID3D12GraphicsCommandList* list, bool temporalValid)
{
    if (!ready_) return;
    qn_ = 0; stamp(list);
    const auto NPSR = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, U = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    // 1. luma pyramid
    to(list, half_[0].Get(), U); to(list, half_[1].Get(), U);
    { const float c[8] = { ub(W_ / 2), ub(H_ / 2) }; luma_.bind(list, c, gpuHandleOf(luma_, 0).ptr, gpuHandleOf(luma_, 2).ptr);
      list->Dispatch((W_ / 2 + 15) / 16, (H_ / 2 + 15) / 16, 1); }
    to(list, half_[0].Get(), NPSR); to(list, half_[1].Get(), NPSR);
    to(list, quarter_[0].Get(), U); to(list, quarter_[1].Get(), U);
    { const float c[8] = { ub(W_ / 4), ub(H_ / 4) }; down_.bind(list, c, gpuHandleOf(down_, 0).ptr, gpuHandleOf(down_, 2).ptr);
      list->Dispatch((W_ / 4 + 15) / 16, (H_ / 4 + 15) / 16, 1); }
    to(list, quarter_[0].Get(), NPSR); to(list, quarter_[1].Get(), NPSR);
    to(list, eighth_[0].Get(), U); to(list, eighth_[1].Get(), U);
    { const float c[8] = { ub(W_ / 8), ub(H_ / 8) }; down_.bind(list, c, gpuHandleOf(down_, 4).ptr, gpuHandleOf(down_, 6).ptr);
      list->Dispatch((W_ / 8 + 15) / 16, (H_ / 8 + 15) / 16, 1); }
    to(list, eighth_[0].Get(), NPSR); to(list, eighth_[1].Get(), NPSR);
    stamp(list);
    // 2. level 0: phase correlation
    const uint32_t nw = n0x_ * n0y_;
    to(list, spec_.Get(), U); to(list, cross_.Get(), U);
    auto fft = [&](uint32_t mode, uint32_t images) {
        const float c[8] = { ub(mode), ub(n0x_), ub(W_ / 8), ub(H_ / 8) };
        fft_.bind(list, c, gpuHandleOf(fft_, 0).ptr, gpuHandleOf(fft_, 2).ptr);
        list->Dispatch(128, nw, images);
        uavBarrier(list, mode < 2 ? spec_.Get() : cross_.Get());
    };
    fft(0, 2); fft(1, 2);
    to(list, spec_.Get(), NPSR);
    { const float c[8] = { ub(nw) }; crossPass_.bind(list, c, gpuHandleOf(crossPass_, 0).ptr, gpuHandleOf(crossPass_, 1).ptr);
      list->Dispatch((128 * nw + 15) / 16, 8, 1); uavBarrier(list, cross_.Get()); }
    to(list, spec_.Get(), U);
    fft(2, 1); fft(3, 1);
    to(list, cross_.Get(), NPSR); to(list, f0_.Get(), U);
    { const float c[8] = { ub(n0x_) }; argmax_.bind(list, c, gpuHandleOf(argmax_, 0).ptr, gpuHandleOf(argmax_, 1).ptr);
      list->Dispatch(nw, 1, 1); }
    to(list, f0_.Get(), NPSR);
    stamp(list);
    // 3. constrained window searches
    for (int l = 0; l < 5; ++l) {
        auto& lv = levels_[l];
        const uint32_t pw = l == 0 ? 1024 : levels_[l - 1].win, pnx = l == 0 ? n0x_ : levels_[l - 1].nx, pny = l == 0 ? n0y_ : levels_[l - 1].ny;
        to(list, lv.field.Get(), U);
        // object-3 (audit 3): several windows per group when the offsets fill only part of 128 threads
        const uint32_t side2 = (2 * lv.radius + 1) * (2 * lv.radius + 1); uint32_t seg = 1; while (seg < side2) seg <<= 1;
        const uint32_t perGroup = seg >= 128 ? 1 : 128 / seg;
        const float c[16] = { ub(W_ / lv.scale), ub(H_ / lv.scale), ub(lv.scale), ub(lv.win), ub(W_), ub(H_), ub(lv.nx), ub(lv.ny),
                              ub(pw), ub(pnx), ub(pny), ub(lv.radius), ub(lv.step), ub(perGroup), 0, 0 };
        search_.bind(list, c, gpuHandleOf(search_, l * 4).ptr, gpuHandleOf(search_, l * 4 + 3).ptr);
        list->Dispatch((lv.nx + perGroup - 1) / perGroup, lv.ny, 1);
        to(list, lv.field.Get(), NPSR);
        stamp(list);
    }
    // 4. blocks: temporal prediction, pyramid, FidelityFX
    const uint32_t q = parity_;
    to(list, temporal_[q ^ 1].Get(), NPSR); to(list, temporal_[q].Get(), U);
    const auto& f = levels_[4];
    const float c[16] = { ub(gw_), ub(gh_), ub(W_ / 2), ub(H_ / 2), ub(W_), ub(H_), ub(f.win), ub(f.nx), ub(f.ny),
                          ub(temporalValid ? 1u : 0u), 0.8f, 0.7f, ub(cstep_), ub(trad_), ub(cstep32_), ub(farT_ | (farA_ << 16)) };
    final_.bind(list, c, gpuHandleOf(final_, q * 7).ptr, gpuHandleOf(final_, q * 7 + 5).ptr);
    list->Dispatch((gw_ + 7) / 8, (gh_ + 7) / 8, 1);
    uavBarrier(list, out_.Get());
    to(list, temporal_[q].Get(), NPSR);
    stamp(list);
    if (plane_) {
        // 5. per-tile planes over the final field, then the per-pixel XeSS motion
        to(list, plane_.Get(), U);
        const auto& l64 = levels_[4];
        const float pc[12] = { ub(gw_), ub(gh_), ub(W_ / 2), ub(H_ / 2), ub(W_), ub(H_), ub(l64.win), ub(l64.nx), ub(l64.ny), planeTr_, 0, 0 };
        planeFit_.bind(list, pc, gpuHandleOf(planeFit_, q * 5).ptr, gpuHandleOf(planeFit_, q * 5 + 4).ptr);
        list->Dispatch((gw_ + 15) / 16, (gh_ + 15) / 16, 1);
        to(list, plane_.Get(), NPSR);
        if (grow_) {
            stamp(list);
            for (auto* r : { tgBg_.Get(), tgCost_.Get(), tgLab_[0].Get(), tgLab_[1].Get(), tgCount_.Get(), tgMisc_.Get(), tgList_.Get(), tgModel_.Get(),
                             tgSt_[0].Get(), tgSt_[1].Get(), tgJfa_[0].Get(), tgJfa_[1].Get(), tgRnd_.Get(), tgObj_.Get(), tgBase_.Get(), tgCand_.Get(), thin_.Get() })
                to(list, r, U);
            const uint32_t cw = (gw_ + 7) / 8, ch = (gh_ + 7) / 8, bx = (gw_ + 7) / 8, by = (gh_ + 7) / 8, tx = (cw + 7) / 8, ty = (ch + 7) / 8;
            for (auto* r : { tgMem_[0].Get(), tgMem_[1].Get(), tgMemModel_.Get(), tgSums_.Get(), tgCam_.Get(), tgConf_.Get(), tgFill_[0].Get(), tgFill_[1].Get(), tgFill_[2].Get(), tgCoarse_.Get(), tgOwn_.Get(), tgPin_.Get() }) to(list, r, U);
            const float memDecay = temporalValid ? tgMemDecay_ : 0.0f;   // a history break forgets the object
            bool pinFused = false;
            auto run = [&](uint32_t st, uint32_t a, uint32_t gx, uint32_t gy) {
                const float gc[60] = { ub(gw_), ub(gh_), ub(W_ / 2), ub(H_ / 2), ub(W_ / 4), ub(H_ / 4), ub(st), ub(a), ub(cw), ub(ch),
                                       tgReach_, tgAgree_, tgAccept_, 10.0f, 12.0f, ub(30), ub(workW_), ub(workH_), float(tgMargin_), tgMarginZero_ ? 1.0f : 0.0f,
                                       tgMemOn_ ? 1.0f : 0.0f, memDecay, tgCentreEdge_, ub(tgMemP_), tgTex_, tgGap_, tgEll_[0], tgEll_[1], tgGlobal_ ? 1.0f : 0.0f, tgConfOn_ ? 1.0f : 0.0f, tgConfForce_, float(tgDetector_), tgFillOn_ ? 1.0f : 0.0f, tgFillR_, tgFillD_, tgMemOn_ ? tgVeto_ : 0.0f,
                                       float(tgSeedBg_), tgCamRes_, tgVecSel_ ? 1.0f : 0.0f, tgPinOn_ ? 1.0f : 0.0f,
                                       tgPinK_, tgPinMin_, tgPinAgree_, tgPinProj_,
                                       tgBypass_, float(tgBypassCam_), float(tgEdgeCost_), float(tgFlatSearched_),
                                       float(tgColSearch_), float(tgColT_), float(tgTie_), float(tgBgRestore_),
                                       tgRecheckRatio_, tgFillCur_ ? 1.0f : 0.0f, pinFused ? 1.0f : 0.0f, float(tgRoi_), float(tgTestModel_), 0, 0, 0 };
                thinGrow_.bind(list, gc, gpuHandleOf(thinGrow_, 0).ptr, gpuHandleOf(thinGrow_, 5).ptr);
                list->Dispatch(gx, gy, 1);
                uavBarrier(list, nullptr);
            };
            if (ufMap_) {   // object-2 diagnostics: union-find caps (count from an earlier frame), at most one line per 10 s
                const uint32_t n = ufMap_[6], nc = ufMap_[0]; const uint64_t now = GetTickCount64();
                if ((n != ufLogged_ || nc != candLogged_) && now - ufLogT_ >= 10000) {
                    if (n != ufLogged_) log::warn("amd-pyr", std::format("thin grow union-find: loop cap hit {} times so far (parts may be split)", n));
                    if (nc != candLogged_) log::warn("amd-pyr", std::format("thin grow: {} growth candidates dropped so far over the 16384 cap (order-dependent)", nc));
                    ufLogged_ = n; candLogged_ = nc; ufLogT_ = now;
                }
            }
            const bool prof = growProf_, prof2 = growProf2_;   // 2: stamps inside the fill and the pinned cut
            if (!(tgMemOn_ && tgGlobal_ && tgSeedBg_ == 1)) { run(0, 0, cw, ch); run(1, 0, cw, ch); }   // the 41x41 median: not needed with the camera model alone
            if (prof) stamp(list);
            if (tgMemOn_) { run(25, 0, ((gw_ + 7) / 8 + 7) / 8, ((gh_ + 7) / 8 + 7) / 8); if (tgGlobal_) run(26, 0, 1, 1); if (prof) stamp(list); }
            run(2, 0, bx, by); if (prof) stamp(list);
            run(3, 0, bx, by); run(18, 0, bx, by);   // connected parts: union-find, then labels into lab1
            const uint32_t p = 1;
            if (prof) stamp(list);
            run(4, p, bx, by); run(5, p, bx, by); run(6, p, bx, by); run(7, 0, 300, 1); run(8, 0, 1, 1);
            if (tgMemOn_ && !tgVecSel_) run(24, 0, 1, 1);
            if (prof) stamp(list);
            uint32_t s = 0;
            for (uint32_t r = 0; r < tgRounds_; ++r) {
                run(9, s, bx, by);
                // object tiles of 8x8 blocks and a jump flood over them (reach 250 px = 4 tiles; steps 4, 2, 1)
                run(16, 0, tx, ty);
                uint32_t j = 0;
                for (uint32_t step : { 4u, 2u, 1u }) { run(17, step | (j << 8), tx, ty); j ^= 1; }
                if (prof) stamp(list);
                run(11, s | (j << 1), bx, by); run(15, 0, 128, 128);
                if (prof) stamp(list);
                run(12, s, bx, by); s ^= 1;
                run(13, s, bx, by); s ^= 1;
                run(13, s, bx, by); s ^= 1;
                if (prof) stamp(list);
            }
            run(14, s, bx, by);
            if (prof) stamp(list);
            if (tgVecSel_) { run(36, s, bx, by); run(37, 0, 1, 1); run(24, 0, 1, 1); }   // own vectors, the object model refitted on them, kept
            if (prof) stamp(list);
            const bool enclose = tgFillOn_ && tgFillD_ > 0;
            const bool memFirst = enclose && !tgFillCur_;
            pinFused = tgVecSel_ && tgPinOn_ && !tgRecheck_;   // budget: the pinned flags (39) written by the vector choice (38)
            if (tgMemOn_ && (!tgFillOn_ || memFirst)) run(23, s, bx, by);   // mode 1: memory, then the fill over it
            if (tgPinOn_) run(41, s, bx, by);   // pinned flags before the fill
            if (prof) stamp(list);
            if (tgFillOn_) {   // fill: closing, holes, parts, keep the part with the object
                const uint32_t cgw = (gw_ + 3) / 4, cgh = (gh_ + 3) / 4;
                run(28, s, bx, by); run(29, s, bx, by); if (prof2) stamp(list);
                if (!enclose) {
                    run(34, 0, (cgw + 7) / 8, (cgh + 7) / 8);
                    for (int it = 0; it < 2; ++it) for (uint32_t d = 0; d < 4; ++d) run(35, d, (std::max(cgw, cgh) + 7) / 8, 1);   // one line per thread
                }
                run(30, 0, bx, by); if (prof2) stamp(list); run(3, 0, bx, by); run(18, 0, bx, by); if (prof2) stamp(list);
                run(31, s, bx, by); run(32, 0, bx, by); run(33, s, bx, by);
            }
            if (tgMemOn_ && tgFillOn_ && !memFirst) run(23, s, bx, by);   // mode 2 / FILL_CUR: memory over the filled mask
            if (prof) stamp(list);
            if (tgVecSel_) run(38, s, bx, by);   // the final object mask's vectors, chosen by cost
            if (tgRecheck_) run(49, s, bx, by);   // remembered / filled patterned blocks the camera explains better: out
            if (prof) stamp(list);
            if (tgPinOn_) {   // not pinned: out of the mask; no pattern: only as an inside; then one part again
                if (!pinFused) run(39, s, bx, by);
                if (prof2) stamp(list); run(40, s, bx, by); if (prof2) stamp(list);
                run(42, s, bx, by); run(3, 0, bx, by); run(18, 0, bx, by); if (prof2) stamp(list); run(44, s, bx, by); run(32, 0, bx, by); run(43, s, bx, by);
            }
            if (prof2) stamp(list);
            run(27, 0, 1, 1);   // the object confidence (C = 1 without memory / VEYRA_AMD_THIN_CONF=0)
            if (tgBgRestore_ && tgFillOn_) { run(45, s, bx, by); run(46, s, bx, by); run(47, s, bx, by); }   // background restored around the zone
            if (prof) stamp(list);
            if (tgUiOn_ || tgObjOn_) { to(list, tgUi_.Get(), U); run(20, s, bx, by); to(list, tgUi_.Get(), D3D12_RESOURCE_STATE_COMMON); }
            if (tgMargin_) { to(list, tgMarginTex_.Get(), U); run(21, s, bx, by); to(list, tgMarginTex_.Get(), NPSR); }
            if (zoneDebug_) { to(list, zone_.Get(), U); run(22, s, bx, by); to(list, zone_.Get(), D3D12_RESOURCE_STATE_COMMON); }
            else if (typesOut_) { to(list, zone_.Get(), U); run(48, s, bx, by); to(list, zone_.Get(), D3D12_RESOURCE_STATE_COMMON); }   // offline block types
            if (ufRead_) {   // the union-find cap counter to the readback buffer
                to(list, tgList_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION dst{}; dst.pResource = ufRead_.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R32_UINT, 7, 1, 1, 256 };
                D3D12_TEXTURE_COPY_LOCATION src{}; src.pResource = tgList_.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
                const D3D12_BOX box{ 4089, 0, 0, 4096, 1, 1 };   // [0] candidates dropped (B6), [6] union-find caps
                list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                to(list, tgList_.Get(), U);
            }
            for (auto* r : { tgMem_[0].Get(), tgMem_[1].Get(), tgMemModel_.Get(), tgSums_.Get(), tgCam_.Get(), tgConf_.Get(), tgFill_[0].Get(), tgFill_[1].Get(), tgFill_[2].Get(), tgCoarse_.Get(), tgOwn_.Get(), tgPin_.Get() }) to(list, r, D3D12_RESOURCE_STATE_COMMON);
            tgMemP_ ^= 1u;
            to(list, thin_.Get(), NPSR);
            if (prof) stamp(list);
        }
        to(list, motion_.Get(), U);
        const float ec[12] = { ub(gw_), ub(gh_), ub(W_), ub(H_), ub(workW_), ub(workH_), ub(testMotionInf_), 0, center_[0], center_[1], center_[2], centerOn_ ? 1.0f : 0.0f };
        planeExpand_.bind(list, ec, gpuHandleOf(planeExpand_, 0).ptr, gpuHandleOf(planeExpand_, 1).ptr);
        list->Dispatch((workW_ + 15) / 16, (workH_ + 15) / 16, 1);
        if (grow_ && growProf_) stamp(list);
        if (blurPx_) {
            uavBarrier(list, nullptr);   // motion_ and (masked) motionPlain_
            for (auto& t : blurLow_) to(list, t.Get(), U);
            if (blurMasked_) { to(list, tgUi_.Get(), NPSR); to(list, tgConf_.Get(), U); to(list, plane_.Get(), U); }
            const uint32_t lw = (workW_ + 3) / 4, lh = (workH_ + 3) / 4, r = std::max(1u, blurPx_ / 4);
            for (uint32_t st = 0; st < 4; ++st) {
                const float bc[20] = { ub(workW_), ub(workH_), ub(lw), ub(lh), ub(st), ub(r), float(r) / 2.0f, blurMasked_ ? 1.0f : 0.0f,
                    ub(gw_), ub(gh_), ub(W_), ub(H_), edgeBlur_, obvOn_ ? 1.0f : 0.0f, obvDump_ ? 1.0f : 0.0f, 0, center_[0], center_[1], center_[2], centerOn_ ? 1.0f : 0.0f };
                blur_.bind(list, bc, gpuHandleOf(blur_, 0).ptr, gpuHandleOf(blur_, 1).ptr);
                if (st == 3) list->Dispatch((workW_ + 15) / 16, (workH_ + 15) / 16, 1); else list->Dispatch((lw + 15) / 16, (lh + 15) / 16, 1);
                uavBarrier(list, nullptr);
                if (grow_ && growProf_) stamp(list);
            }
            for (auto& t : blurLow_) to(list, t.Get(), D3D12_RESOURCE_STATE_COMMON);
            if (blurMasked_) { to(list, tgUi_.Get(), D3D12_RESOURCE_STATE_COMMON); to(list, tgConf_.Get(), D3D12_RESOURCE_STATE_COMMON); to(list, plane_.Get(), NPSR); }
        }
        to(list, motion_.Get(), D3D12_RESOURCE_STATE_COMMON);
        stamp(list);
    }
    if (qheap_) list->ResolveQueryData(qheap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, qn_, qread_.Get(), 0);
    parity_ ^= 1;
}
}
