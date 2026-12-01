// Veyra-AMD: headless FidelityFX optical flow on a frame sequence (offline experiments).
// usage: veyra_amd_of_tool <frames.bgra> <width> <height> <count> <out.flow> [out.pyr]
// frames.bgra: count frames of width*height*4 bytes (B8G8R8A8). out.flow: for every frame the
// raw FidelityFX vectors (R16G16_SINT, one per 8x8 block, current->previous as Veyra reads them),
// preceded by a 16-byte header {rawW, rawH, count, 0}. Frame 0 is a reset frame.
// With out.pyr also runs AmdFlowPyramid (VEYRA_AMD_FLOW_PYRAMID) on the same pair and writes its
// field in the same format (frame 0: zeros; frame 1: no temporal prediction).
#include "veyra/guidance/AmdOpticalFlow.h"
#include "veyra/pipeline/AmdFlowPyramid.h"
#include "veyra/pipeline/GpuPassUtils.h"
#include "veyra/gfx/D3D12DeviceContext.h"
#include "veyra/gfx/CommandSlotRing.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <vector>
using namespace veyra;
using namespace veyra::pipeline;

int main(int argc,char** argv){
    if(argc<6){std::cerr<<"usage: veyra_amd_of_tool <frames.bgra> <w> <h> <count> <out.flow> [out.pyr]\n";return 2;}
    const uint32_t W=uint32_t(std::atoi(argv[2])),H=uint32_t(std::atoi(argv[3])),N=uint32_t(std::atoi(argv[4]));
    FILE* in=nullptr;if(fopen_s(&in,argv[1],"rb")||!in){std::cerr<<"cannot open input\n";return 2;}
    gfx::D3D12DeviceContext ctx;gfx::CommandSlotRing ring;Status st;gfx::DeviceContextDesc dd;
    if(!ctx.initialize(dd,st)||!ring.initialize(ctx.device(),ctx.directQueue(),ctx.fence(),ctx.fenceEvent(),2,st)){std::cerr<<"device init failed\n";return 2;}
    guidance::AmdOpticalFlow of;
    if(!of.initialize(ctx.device(),W,H)){std::cerr<<"AMD OF init failed\n";return 2;}
    const uint32_t rw=of.width(),rh=of.height();
    auto color=makeTexture(ctx.device(),W,H,DXGI_FORMAT_B8G8R8A8_UNORM,false);
    auto prevColor=makeTexture(ctx.device(),W,H,DXGI_FORMAT_B8G8R8A8_UNORM,false);
    const uint32_t inPitch=(W*4+255)&~255u,outPitch=(rw*4+255)&~255u;
    auto upload=makeUploadBuffer(ctx.device(),uint64_t(inPitch)*H);
    ComPtr<ID3D12Resource> readback;
    {D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_READBACK;D3D12_RESOURCE_DESC rd{};rd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;rd.Width=uint64_t(outPitch)*rh;rd.Height=1;rd.DepthOrArraySize=1;rd.MipLevels=1;rd.SampleDesc.Count=1;rd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
     if(FAILED(ctx.device()->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&readback))))return 2;}
    if(!color||!prevColor||!upload)return 2;
    const bool pyr=argc>6;AmdFlowPyramid pyramid;FILE* outP=nullptr;
    if(pyr){
        if(!pyramid.initialize(ctx.device(),W,H,rw,rh,prevColor.Get(),color.Get(),of.vectors())){std::cerr<<"pyramid init failed\n";return 2;}
        if(fopen_s(&outP,argv[6],"wb")||!outP)return 2;const uint32_t h2[4]={rw,rh,N,0};fwrite(h2,4,4,outP);
    }
    FILE* out=nullptr;if(fopen_s(&out,argv[5],"wb")||!out){std::cerr<<"cannot open output\n";return 2;}
    const uint32_t hdr[4]={rw,rh,N,0};fwrite(hdr,4,4,out);
    std::vector<uint8_t> frame(size_t(W)*H*4),flow(size_t(rw)*rh*4);
    auto barrier=[](ID3D12GraphicsCommandList* l,ID3D12Resource* r,D3D12_RESOURCE_STATES a,D3D12_RESOURCE_STATES b){D3D12_RESOURCE_BARRIER x{};x.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;x.Transition={r,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,a,b};l->ResourceBarrier(1,&x);};
    auto readTex=[&](ID3D12Resource* tex,D3D12_RESOURCE_STATES state)->bool{
        unsigned s=0;auto* l=ring.acquireNext(s,st);if(!l)return false;
        barrier(l,tex,state,D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION a{},b{};a.pResource=tex;a.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        b.pResource=readback.Get();b.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;b.PlacedFootprint.Footprint={DXGI_FORMAT_R16G16_SINT,rw,rh,1,outPitch};
        l->CopyTextureRegion(&b,0,0,0,&a,nullptr);
        barrier(l,tex,D3D12_RESOURCE_STATE_COPY_SOURCE,state);
        if(!ring.submitAndSignal(s)||!ring.waitIdle())return false;
        uint8_t* q=nullptr;D3D12_RANGE r{0,size_t(outPitch)*rh};if(FAILED(readback->Map(0,&r,reinterpret_cast<void**>(&q))))return false;
        for(uint32_t y=0;y<rh;++y)std::memcpy(flow.data()+size_t(y)*rw*4,q+size_t(y)*outPitch,size_t(rw)*4);
        D3D12_RANGE none{0,0};readback->Unmap(0,&none);return true;
    };
    const auto NPSR=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,C=D3D12_RESOURCE_STATE_COMMON;
    std::chrono::steady_clock::time_point pyrStart;double pyrMs=0;int pyrN=0;std::vector<double> stageSum;
    if(pyr){UINT64 f=0;if(SUCCEEDED(ctx.directQueue()->GetTimestampFrequency(&f))&&f)pyramid.enableProfile(f);}
    std::string planeOut;
    if(char* pv=nullptr;pyr&&_dupenv_s(&pv,nullptr,"VEYRA_PLANE_OUT")==0&&pv){planeOut=pv;free(pv);if(!pyramid.enablePlane(W,H)){std::cerr<<"plane init failed: planes off, the pyramid field only\n";planeOut.clear();}}
    // GPU time of the FidelityFX dispatch itself
    UINT64 tsFreq=0;ctx.directQueue()->GetTimestampFrequency(&tsFreq);double ofMs=0;int ofN=0;
    ComPtr<ID3D12QueryHeap> ofHeap;ComPtr<ID3D12Resource> ofRead;
    {D3D12_QUERY_HEAP_DESC qd{};qd.Type=D3D12_QUERY_HEAP_TYPE_TIMESTAMP;qd.Count=2;ctx.device()->CreateQueryHeap(&qd,IID_PPV_ARGS(&ofHeap));
     D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_READBACK;D3D12_RESOURCE_DESC rd{};rd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;rd.Width=16;rd.Height=1;rd.DepthOrArraySize=1;rd.MipLevels=1;rd.SampleDesc.Count=1;rd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
     ctx.device()->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&ofRead));}
    for(uint32_t k=0;k<N;++k){
        if(fread(frame.data(),1,frame.size(),in)!=frame.size()){std::cerr<<"short input at frame "<<k<<"\n";return 2;}
        uint8_t* p=nullptr;if(FAILED(upload->Map(0,nullptr,reinterpret_cast<void**>(&p))))return 2;
        for(uint32_t y=0;y<H;++y)std::memcpy(p+size_t(y)*inPitch,frame.data()+size_t(y)*W*4,size_t(W)*4);
        upload->Unmap(0,nullptr);
        unsigned slot=0;auto* list=ring.acquireNext(slot,st);if(!list)return 2;
        if(k>0)list->CopyResource(prevColor.Get(),color.Get());
        barrier(list,color.Get(),C,D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst{},srcLoc{};dst.pResource=color.Get();dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLoc.pResource=upload.Get();srcLoc.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;srcLoc.PlacedFootprint.Footprint={DXGI_FORMAT_B8G8R8A8_UNORM,W,H,1,inPitch};
        list->CopyTextureRegion(&dst,0,0,0,&srcLoc,nullptr);
        barrier(list,color.Get(),D3D12_RESOURCE_STATE_COPY_DEST,C);
        if(ofHeap)list->EndQuery(ofHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0);
        if(!of.dispatch(list,color.Get(),k==0)){std::cerr<<"dispatch failed\n";return 2;}
        if(ofHeap){list->EndQuery(ofHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,1);list->ResolveQueryData(ofHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0,2,ofRead.Get(),0);}
        if(pyr&&k>0){
            if(!ring.submitAndSignal(slot)||!ring.waitIdle())return 2;
            list=ring.acquireNext(slot,st);if(!list)return 2;
            pyrStart=std::chrono::steady_clock::now();
            barrier(list,of.vectors(),C,NPSR);barrier(list,color.Get(),C,NPSR);barrier(list,prevColor.Get(),C,NPSR);
            barrier(list,pyramid.output(),C,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            // VEYRA_RESET_AT=<k>: a history break at frame k as well (frame 0 always is one)
            static const int resetAt=[]{char* v=nullptr;int r=-1;if(_dupenv_s(&v,nullptr,"VEYRA_RESET_AT")==0&&v){r=atoi(v);free(v);}return r;}();
            // VEYRA_APP_PATH (object-5, B1): 0 = the application before object-5 (no dispatch on the reset frame, the next one temporal),
            // 1 = the application from object-5 (no dispatch on the reset frame, the next pair a first pair); unset: the tool's own path
            static const int appPath=[]{char* v=nullptr;int r=-1;if(_dupenv_s(&v,nullptr,"VEYRA_APP_PATH")==0&&v){r=atoi(v);free(v);}return r;}();
            const bool skipDispatch=appPath>=0&&int(k)==resetAt;
            const bool temporalArg=appPath<0?(k>1&&int(k)!=resetAt):appPath==0?(k>1):(k>1&&int(k)!=resetAt+1);
            if(!skipDispatch)pyramid.dispatch(list,temporalArg);
            barrier(list,pyramid.output(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,C);
            barrier(list,of.vectors(),NPSR,C);barrier(list,color.Get(),NPSR,C);barrier(list,prevColor.Get(),NPSR,C);
        }
        if(!ring.submitAndSignal(slot)||!ring.waitIdle()){std::cerr<<"submit failed\n";return 2;}
        if(ofHeap&&k>1){uint64_t* t=nullptr;D3D12_RANGE r{0,16};if(SUCCEEDED(ofRead->Map(0,&r,reinterpret_cast<void**>(&t)))){ofMs+=double(t[1]-t[0])*1000.0/double(tsFreq);++ofN;D3D12_RANGE z{0,0};ofRead->Unmap(0,&z);}}
        if(pyr&&k>1){pyrMs+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-pyrStart).count();++pyrN;
            const auto sm=pyramid.stageMs();if(stageSum.size()<sm.size())stageSum.resize(sm.size(),0.0);for(size_t i=0;i<sm.size();++i)stageSum[i]+=sm[i];}
        if(!readTex(of.vectors(),C))return 2;
        fwrite(flow.data(),1,flow.size(),out);
        if(pyr){
            if(k>0){if(!readTex(pyramid.output(),C))return 2;}else std::fill(flow.begin(),flow.end(),uint8_t(0));
            if(!planeOut.empty()&&k>0){
                // the plane field of this frame (float (dy, dx) per block), appended
                auto* f=pyramid.planeField();const auto d=f->GetDesc();const uint32_t fw=uint32_t(d.Width),fh=d.Height,pitch=(fw*8+255)&~255u;
                ComPtr<ID3D12Resource> rb;D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_READBACK;D3D12_RESOURCE_DESC rd{};rd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;rd.Width=uint64_t(pitch)*fh;rd.Height=1;rd.DepthOrArraySize=1;rd.MipLevels=1;rd.SampleDesc.Count=1;rd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if(FAILED(ctx.device()->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&rb))))return 2;
                unsigned s4=0;auto* l4=ring.acquireNext(s4,st);if(!l4)return 2;
                barrier(l4,f,NPSR,D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION a{},b{};a.pResource=f;a.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;b.pResource=rb.Get();b.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;b.PlacedFootprint.Footprint={DXGI_FORMAT_R32G32_FLOAT,fw,fh,1,pitch};
                l4->CopyTextureRegion(&b,0,0,0,&a,nullptr);barrier(l4,f,D3D12_RESOURCE_STATE_COPY_SOURCE,NPSR);
                if(!ring.submitAndSignal(s4)||!ring.waitIdle())return 2;
                uint8_t* q=nullptr;if(FAILED(rb->Map(0,nullptr,reinterpret_cast<void**>(&q))))return 2;
                FILE* pf=nullptr;if(fopen_s(&pf,planeOut.c_str(),k==1?"wb":"ab")==0&&pf){for(uint32_t y=0;y<fh;++y)fwrite(q+size_t(y)*pitch,1,size_t(fw)*8,pf);fclose(pf);}
                rb->Unmap(0,nullptr);
            }
            // VEYRA_MOTION_OUT=<file> (with VEYRA_PLANE_OUT): the per-pixel XeSS motion (R16G16 float, (dx, dy) work px), appended
            if(char* mp=nullptr;k>0&&pyramid.motion()&&_dupenv_s(&mp,nullptr,"VEYRA_MOTION_OUT")==0&&mp){
                auto* f=pyramid.motion();const auto d=f->GetDesc();const uint32_t fw=uint32_t(d.Width),fh=d.Height,pitch=(fw*4+255)&~255u;
                ComPtr<ID3D12Resource> rb;D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_READBACK;D3D12_RESOURCE_DESC rd{};rd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;rd.Width=uint64_t(pitch)*fh;rd.Height=1;rd.DepthOrArraySize=1;rd.MipLevels=1;rd.SampleDesc.Count=1;rd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if(FAILED(ctx.device()->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&rb))))return 2;
                unsigned s4=0;auto* l4=ring.acquireNext(s4,st);if(!l4)return 2;
                barrier(l4,f,C,D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION a{},b{};a.pResource=f;a.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;b.pResource=rb.Get();b.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;b.PlacedFootprint.Footprint={DXGI_FORMAT_R16G16_FLOAT,fw,fh,1,pitch};
                l4->CopyTextureRegion(&b,0,0,0,&a,nullptr);barrier(l4,f,D3D12_RESOURCE_STATE_COPY_SOURCE,C);
                if(!ring.submitAndSignal(s4)||!ring.waitIdle())return 2;
                uint8_t* q=nullptr;if(FAILED(rb->Map(0,nullptr,reinterpret_cast<void**>(&q))))return 2;
                FILE* pf=nullptr;if(fopen_s(&pf,mp,k==1?"wb":"ab")==0&&pf){for(uint32_t y=0;y<fh;++y)fwrite(q+size_t(y)*pitch,1,size_t(fw)*4,pf);fclose(pf);}
                rb->Unmap(0,nullptr);free(mp);
            }
            // VEYRA_MASK_OUT=<file> (with VEYRA_AMD_XESS_DEPTH_OBJ or THIN_UI): the object block mask (R8 per 8x8 block), appended
            if(char* mp=nullptr;k>0&&pyramid.objectMask()&&_dupenv_s(&mp,nullptr,"VEYRA_MASK_OUT")==0&&mp){
                auto* f=pyramid.objectMask();const auto d=f->GetDesc();const uint32_t fw=uint32_t(d.Width),fh=d.Height,pitch=(fw+255)&~255u;
                ComPtr<ID3D12Resource> rb;D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_READBACK;D3D12_RESOURCE_DESC rd{};rd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;rd.Width=uint64_t(pitch)*fh;rd.Height=1;rd.DepthOrArraySize=1;rd.MipLevels=1;rd.SampleDesc.Count=1;rd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if(FAILED(ctx.device()->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&rb))))return 2;
                unsigned s4=0;auto* l4=ring.acquireNext(s4,st);if(!l4)return 2;
                barrier(l4,f,C,D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION a{},b{};a.pResource=f;a.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;b.pResource=rb.Get();b.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;b.PlacedFootprint.Footprint={DXGI_FORMAT_R8_UNORM,fw,fh,1,pitch};
                l4->CopyTextureRegion(&b,0,0,0,&a,nullptr);barrier(l4,f,D3D12_RESOURCE_STATE_COPY_SOURCE,C);
                if(!ring.submitAndSignal(s4)||!ring.waitIdle())return 2;
                uint8_t* q=nullptr;if(FAILED(rb->Map(0,nullptr,reinterpret_cast<void**>(&q))))return 2;
                FILE* pf=nullptr;if(fopen_s(&pf,mp,k==1?"wb":"ab")==0&&pf){for(uint32_t y=0;y<fh;++y)fwrite(q+size_t(y)*pitch,1,size_t(fw),pf);fclose(pf);}
                rb->Unmap(0,nullptr);free(mp);
            }
            // VEYRA_TYPES_OUT=<file>: the object block types (R8 per 8x8 block: 0 none, 85 seed/growth, 170 filled, 255 remembered), appended
            if(char* mp=nullptr;k>0&&pyramid.typesOut()&&pyramid.zoneGrid()&&_dupenv_s(&mp,nullptr,"VEYRA_TYPES_OUT")==0&&mp){
                auto* f=pyramid.zoneGrid();const auto d=f->GetDesc();const uint32_t fw=uint32_t(d.Width),fh=d.Height,pitch=(fw+255)&~255u;
                ComPtr<ID3D12Resource> rb;D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_READBACK;D3D12_RESOURCE_DESC rd{};rd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;rd.Width=uint64_t(pitch)*fh;rd.Height=1;rd.DepthOrArraySize=1;rd.MipLevels=1;rd.SampleDesc.Count=1;rd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if(FAILED(ctx.device()->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&rb))))return 2;
                unsigned s4=0;auto* l4=ring.acquireNext(s4,st);if(!l4)return 2;
                barrier(l4,f,C,D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION a{},b{};a.pResource=f;a.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;b.pResource=rb.Get();b.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;b.PlacedFootprint.Footprint={DXGI_FORMAT_R8_UNORM,fw,fh,1,pitch};
                l4->CopyTextureRegion(&b,0,0,0,&a,nullptr);barrier(l4,f,D3D12_RESOURCE_STATE_COPY_SOURCE,C);
                if(!ring.submitAndSignal(s4)||!ring.waitIdle())return 2;
                uint8_t* q=nullptr;if(FAILED(rb->Map(0,nullptr,reinterpret_cast<void**>(&q))))return 2;
                FILE* pf=nullptr;if(fopen_s(&pf,mp,k==1?"wb":"ab")==0&&pf){for(uint32_t y=0;y<fh;++y)fwrite(q+size_t(y)*pitch,1,size_t(fw),pf);fclose(pf);}
                rb->Unmap(0,nullptr);free(mp);
            }
            // VEYRA_CONF_OUT=<file>: the object confidence state (float4: C, centre x, y, had an object), appended
            if(char* mp=nullptr;k>0&&pyramid.objectConfidence()&&_dupenv_s(&mp,nullptr,"VEYRA_CONF_OUT")==0&&mp){
                auto* f=pyramid.objectConfidence();
                ComPtr<ID3D12Resource> rb;D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_READBACK;D3D12_RESOURCE_DESC rd{};rd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;rd.Width=256;rd.Height=1;rd.DepthOrArraySize=1;rd.MipLevels=1;rd.SampleDesc.Count=1;rd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if(FAILED(ctx.device()->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&rb))))return 2;
                unsigned s4=0;auto* l4=ring.acquireNext(s4,st);if(!l4)return 2;
                barrier(l4,f,C,D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION a{},b{};a.pResource=f;a.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;b.pResource=rb.Get();b.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;b.PlacedFootprint.Footprint={DXGI_FORMAT_R32G32B32A32_FLOAT,1,1,1,256};
                l4->CopyTextureRegion(&b,0,0,0,&a,nullptr);barrier(l4,f,D3D12_RESOURCE_STATE_COPY_SOURCE,C);
                if(!ring.submitAndSignal(s4)||!ring.waitIdle())return 2;
                uint8_t* q=nullptr;if(FAILED(rb->Map(0,nullptr,reinterpret_cast<void**>(&q))))return 2;
                FILE* pf=nullptr;if(fopen_s(&pf,mp,k==1?"wb":"ab")==0&&pf){fwrite(q,1,16,pf);fclose(pf);}
                rb->Unmap(0,nullptr);free(mp);
            }
            // VEYRA_CAM_OUT=<file> (object-5): the camera affine model, 2 x float4 per frame (dx coeffs, valid), (dy coeffs, residual scale)
            if(char* mp=nullptr;k>0&&pyramid.cameraModel()&&_dupenv_s(&mp,nullptr,"VEYRA_CAM_OUT")==0&&mp){
                auto* f=pyramid.cameraModel();
                ComPtr<ID3D12Resource> rb;D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_READBACK;D3D12_RESOURCE_DESC rd{};rd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;rd.Width=256;rd.Height=1;rd.DepthOrArraySize=1;rd.MipLevels=1;rd.SampleDesc.Count=1;rd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if(FAILED(ctx.device()->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&rb))))return 2;
                unsigned s4=0;auto* l4=ring.acquireNext(s4,st);if(!l4)return 2;
                barrier(l4,f,C,D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION a{},b{};a.pResource=f;a.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;b.pResource=rb.Get();b.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;b.PlacedFootprint.Footprint={DXGI_FORMAT_R32G32B32A32_FLOAT,2,1,1,256};
                l4->CopyTextureRegion(&b,0,0,0,&a,nullptr);barrier(l4,f,D3D12_RESOURCE_STATE_COPY_SOURCE,C);
                if(!ring.submitAndSignal(s4)||!ring.waitIdle())return 2;
                uint8_t* q=nullptr;if(FAILED(rb->Map(0,nullptr,reinterpret_cast<void**>(&q))))return 2;
                FILE* pf=nullptr;if(fopen_s(&pf,mp,k==1?"wb":"ab")==0&&pf){fwrite(q,1,32,pf);fclose(pf);}
                rb->Unmap(0,nullptr);free(mp);
            }
            // VEYRA_PYR_DEBUG=<file>: append every frame's pyramid level fields (float2 per window)
            if(char* dbg=nullptr;k>0&&_dupenv_s(&dbg,nullptr,"VEYRA_PYR_DEBUG")==0&&dbg){
                FILE* df=nullptr;if(fopen_s(&df,dbg,k==1?"wb":"ab")==0&&df){
                    for(auto* f:pyramid.debugFields()){
                        const auto d=f->GetDesc();const uint32_t fw=uint32_t(d.Width),fh=d.Height,pitch=(fw*8+255)&~255u;
                        ComPtr<ID3D12Resource> rb;D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_READBACK;D3D12_RESOURCE_DESC rd{};rd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;rd.Width=uint64_t(pitch)*fh;rd.Height=1;rd.DepthOrArraySize=1;rd.MipLevels=1;rd.SampleDesc.Count=1;rd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                        if(FAILED(ctx.device()->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&rb))))return 2;
                        unsigned s4=0;auto* l4=ring.acquireNext(s4,st);if(!l4)return 2;
                        barrier(l4,f,NPSR,D3D12_RESOURCE_STATE_COPY_SOURCE);
                        D3D12_TEXTURE_COPY_LOCATION a{},b{};a.pResource=f;a.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;b.pResource=rb.Get();b.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;b.PlacedFootprint.Footprint={DXGI_FORMAT_R32G32_FLOAT,fw,fh,1,pitch};
                        l4->CopyTextureRegion(&b,0,0,0,&a,nullptr);barrier(l4,f,D3D12_RESOURCE_STATE_COPY_SOURCE,NPSR);
                        if(!ring.submitAndSignal(s4)||!ring.waitIdle())return 2;
                        uint8_t* q=nullptr;if(FAILED(rb->Map(0,nullptr,reinterpret_cast<void**>(&q))))return 2;
                        const uint32_t hd[2]={fw,fh};fwrite(hd,4,2,df);for(uint32_t y=0;y<fh;++y)fwrite(q+size_t(y)*pitch,1,size_t(fw)*8,df);
                        rb->Unmap(0,nullptr);
                    }
                    fclose(df);
                }
                free(dbg);
            }
            fwrite(flow.data(),1,flow.size(),outP);
        }
    }
    if(outP)fclose(outP);
    fclose(out);fclose(in);std::cout<<"ok "<<rw<<"x"<<rh<<" frames "<<N<<(pyr?" +pyramid":"")<<" pyramid_ms "<<(pyrN?pyrMs/pyrN:0.0);
    if(ofN)std::cout<<" amd_of_gpu_ms "<<ofMs/ofN;
    if(pyrN){std::cout<<" gpu_stages_ms";for(double s:stageSum)std::cout<<" "<<s/pyrN;}
    std::cout<<"\n";return 0;
}
