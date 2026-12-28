// Build: as build.cmd, with shader_check.cpp (d3d12.lib dxgi.lib d3dcompiler.lib).
// shader_check [warp|gpu] [write]: Foveation.h's three passes, with the DXBC that ships (FoveationShaders.h) and with the
// same HLSL compiled here by the system's D3DCompile (Wine's, under Proton), as it is and as it was until 2026-12-17
// (which pulsed there), on the same inputs. Run on Windows with
// "write" it keeps the answers in fov_ref.bin; with that file beside it, the shipped DXBC is also compared with them,
// which is the test of the driver (RADV) and of vkd3d-proton.
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <cstdio>
#include <vector>
#include <string>
#include <random>
#include "../../OptiScaler/dlssnr/amd/Foveation.h"
using Microsoft::WRL::ComPtr;
using namespace AmdPreSr;
#define CK(x) do{HRESULT h_=(x);if(FAILED(h_)){printf("FAIL l.%d %08lx\n",__LINE__,h_);exit(1);}}while(0)
int main(int c,char**v){setvbuf(stdout,0,_IONBF,0);bool write=c>2;std::vector<float> ref;if(!write)if(FILE*f=fopen("fov_ref.bin","rb")){fseek(f,0,SEEK_END);ref.resize(ftell(f)/4);rewind(f);fread(ref.data(),4,ref.size(),f);fclose(f);}size_t at=0;bool shipped=true,local=true,old=true;
 bool warp=c>1&&!strcmp(v[1],"warp");UINT W=960,H=540;
 ComPtr<IDXGIFactory4> fac;CK(CreateDXGIFactory1(IID_PPV_ARGS(&fac)));ComPtr<IDXGIAdapter> ad;
 if(!warp)CK(fac->EnumAdapters(0,&ad));
 if(warp)CK(fac->EnumWarpAdapter(IID_PPV_ARGS(&ad)));
 {DXGI_ADAPTER_DESC a{};ad->GetDesc(&a);printf("adapter %ls, %s\n",a.Description,ref.empty()?"no reference":"with the Windows reference");}
 ComPtr<ID3D12Device> d;CK(D3D12CreateDevice(ad.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&d)));
 D3D12_COMMAND_QUEUE_DESC qd{};ComPtr<ID3D12CommandQueue> q;CK(d->CreateCommandQueue(&qd,IID_PPV_ARGS(&q)));
 ComPtr<ID3D12CommandAllocator> al;CK(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&al)));
 ComPtr<ID3D12GraphicsCommandList> l;CK(d->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,al.Get(),0,IID_PPV_ARGS(&l)));
 ComPtr<ID3D12Fence> fe;CK(d->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fe)));UINT64 fv=0;HANDLE ev=CreateEventW(0,0,0,0);
 auto go=[&]{CK(l->Close());ID3D12CommandList*ls[]={l.Get()};q->ExecuteCommandLists(1,ls);CK(q->Signal(fe.Get(),++fv));CK(fe->SetEventOnCompletion(fv,ev));WaitForSingleObject(ev,60000);CK(d->GetDeviceRemovedReason());CK(al->Reset());CK(l->Reset(al.Get(),0));};
 D3D12_DESCRIPTOR_RANGE rg[2]={{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,5,0,0,0},{D3D12_DESCRIPTOR_RANGE_TYPE_UAV,4,0,0,5}};
 D3D12_ROOT_PARAMETER pa[2]{};pa[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;pa[0].DescriptorTable={2,rg};
 pa[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;pa[1].Constants={0,0,22};
 D3D12_ROOT_SIGNATURE_DESC rd{2,pa,0,0,D3D12_ROOT_SIGNATURE_FLAG_NONE};ComPtr<ID3DBlob> b,e;CK(D3D12SerializeRootSignature(&rd,D3D_ROOT_SIGNATURE_VERSION_1,&b,&e));
 ComPtr<ID3D12RootSignature> rs;CK(d->CreateRootSignature(0,b->GetBufferPointer(),b->GetBufferSize(),IID_PPV_ARGS(&rs)));
 const char*en[3]={"WarpColour","WarpGuides","UnwarpResult"};ComPtr<ID3D12PipelineState> ps[3][3];
 const std::pair<const void*,size_t> cso[3]={{Foveation::WarpColour_cso,sizeof Foveation::WarpColour_cso},{Foveation::WarpGuides_cso,sizeof Foveation::WarpGuides_cso},{Foveation::UnwarpResult_cso,sizeof Foveation::UnwarpResult_cso}};
 for(int i=0;i<3;++i)for(int w=0;w<3;++w){ComPtr<ID3DBlob> k,er;D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};pd.pRootSignature=rs.Get();pd.CS={cso[i].first,cso[i].second};
  if(w){std::string src=Foveation::Shader;if(w==2)for(auto p:{std::pair{"Load(uint3(id.xy","Load(int3(id.xy"},{"asint(work-1)","int2(work)-1"},{"asint(full)","int2(full)"}})if(auto q=src.find(p.first);q!=src.npos)src.replace(q,strlen(p.first),p.second);else{printf("the old HLSL needs updating here: %s\n",p.first);return 1;}
   HRESULT h=D3DCompile(src.data(),src.size(),"foveated NR",0,0,en[i],"cs_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&k,&er);if(FAILED(h)){printf("%s: the system's compiler refuses it: %s\n",en[i],er?(char*)er->GetBufferPointer():"");return 1;}
   pd.CS={k->GetBufferPointer(),k->GetBufferSize()};printf("%s%s: system's DXBC %s the shipped one\n",en[i],w==2?" (old HLSL)":"",pd.CS.BytecodeLength==cso[i].second&&!memcmp(pd.CS.pShaderBytecode,cso[i].first,cso[i].second)?"is":"is not");}
  CK(d->CreateComputePipelineState(&pd,IID_PPV_ARGS(&ps[i][w])));}
 ComPtr<ID3D12DescriptorHeap> hp;D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,64,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};CK(d->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&hp)));
 UINT st=d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
 D3D12_HEAP_PROPERTIES df{D3D12_HEAP_TYPE_DEFAULT},up{D3D12_HEAP_TYPE_UPLOAD},rb{D3D12_HEAP_TYPE_READBACK};
 auto mk=[&](UINT w,UINT h,DXGI_FORMAT f){D3D12_RESOURCE_DESC t{};t.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;t.Width=w;t.Height=h;t.DepthOrArraySize=t.MipLevels=1;t.Format=f;t.SampleDesc.Count=1;t.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;ComPtr<ID3D12Resource> r;CK(d->CreateCommittedResource(&df,D3D12_HEAP_FLAG_NONE,&t,D3D12_RESOURCE_STATE_COMMON,0,IID_PPV_ARGS(&r)));return r;};
 auto buf=[&](D3D12_HEAP_PROPERTIES&p,UINT64 s,D3D12_RESOURCE_STATES x){D3D12_RESOURCE_DESC t{};t.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;t.Width=s;t.Height=t.DepthOrArraySize=t.MipLevels=1;t.SampleDesc.Count=1;t.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;ComPtr<ID3D12Resource> r;CK(d->CreateCommittedResource(&p,D3D12_HEAP_FLAG_NONE,&t,x,0,IID_PPV_ARGS(&r)));return r;};
 auto tr=[&](ID3D12Resource*r,D3D12_RESOURCE_STATES a,D3D12_RESOURCE_STATES z){D3D12_RESOURCE_BARRIER x{};x.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;x.Transition={r,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,a,z};l->ResourceBarrier(1,&x);};
 const DXGI_FORMAT F4=DXGI_FORMAT_R32G32B32A32_FLOAT,F2=DXGI_FORMAT_R32G32_FLOAT,F1=DXGI_FORMAT_R32_FLOAT;
 auto put=[&](ID3D12Resource*r,const std::vector<float>&x,int ch){auto t=r->GetDesc();D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;UINT64 tot;d->GetCopyableFootprints(&t,0,1,0,&fp,0,0,&tot);auto u=buf(up,tot,D3D12_RESOURCE_STATE_GENERIC_READ);char*m;CK(u->Map(0,0,(void**)&m));for(UINT y=0;y<t.Height;++y)memcpy(m+fp.Offset+y*fp.Footprint.RowPitch,&x[y*t.Width*ch],t.Width*ch*4);u->Unmap(0,0);tr(r,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);D3D12_TEXTURE_COPY_LOCATION A{r,D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},B{u.Get(),D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};A.SubresourceIndex=0;B.PlacedFootprint=fp;l->CopyTextureRegion(&A,0,0,0,&B,0);tr(r,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COMMON);go();};
 auto get=[&](ID3D12Resource*r,int ch){auto t=r->GetDesc();D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;UINT64 tot;d->GetCopyableFootprints(&t,0,1,0,&fp,0,0,&tot);auto u=buf(rb,tot,D3D12_RESOURCE_STATE_COPY_DEST);tr(r,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);D3D12_TEXTURE_COPY_LOCATION B{r,D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},A{u.Get(),D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};B.SubresourceIndex=0;A.PlacedFootprint=fp;l->CopyTextureRegion(&A,0,0,0,&B,0);tr(r,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);go();std::vector<float> x(t.Width*t.Height*ch);char*m;CK(u->Map(0,0,(void**)&m));for(UINT y=0;y<t.Height;++y)memcpy(&x[y*t.Width*ch],m+fp.Offset+y*fp.Footprint.RowPitch,t.Width*ch*4);return x;};
 std::mt19937 R(7);std::uniform_real_distribution<float> U(0,1);
 for(int mode=1;mode<=3;++mode){auto g=Foveation::MakeGrid(W,H,Foveation::Preset(mode));UINT w=g.workWidth,h=g.workHeight;
  std::vector<float> C(W*H*4),D(W*H),M(W*H*2),WP(w*h*4),RS(w*h*4);
  for(UINT y=0;y<H;++y)for(UINT x=0;x<W;++x){float s=.5f+.5f*sinf(x*.05f)*cosf(y*.04f);for(int k=0;k<3;++k)C[(y*W+x)*4+k]=.8f*s+.2f*U(R);C[(y*W+x)*4+3]=1;D[y*W+x]=U(R);M[(y*W+x)*2]=8*U(R)-4;M[(y*W+x)*2+1]=8*U(R)-4;}
  auto tc=mk(W,H,F4),td=mk(W,H,F1),tm=mk(W,H,F2);put(tc.Get(),C,4);put(td.Get(),D,1);put(tm.Get(),M,2);
  struct{UINT f[2],w[2],g[2];float me[2],ms[2];UINT fl;float s;Foveation::Axis x,y;float j[2];}k{{W,H},{w,h},{W,H},{float(W),float(H)},{1,1},3,.08f,g.x,g.y,{0,0}};
  std::vector<float> warpedRef,res;std::vector<float> o[4][3];
  for(int z=0;z<3;++z){auto wc=mk(w,h,F4),wm=mk(w,h,F2),wd=mk(w,h,F1),rsu=mk(w,h,F4),out=mk(W,H,F4);
   auto cpu=hp->GetCPUDescriptorHandleForHeapStart();auto srv=[&](ID3D12Resource*r){d->CreateShaderResourceView(r,0,cpu);cpu.ptr+=st;};auto uav=[&](ID3D12Resource*r){d->CreateUnorderedAccessView(r,0,0,cpu);cpu.ptr+=st;};
   if(z){put(wc.Get(),warpedRef,4);} 
   auto run=[&](int i,UINT a,UINT b){ID3D12DescriptorHeap*hh=hp.Get();l->SetDescriptorHeaps(1,&hh);l->SetComputeRootSignature(rs.Get());l->SetComputeRootDescriptorTable(0,hp->GetGPUDescriptorHandleForHeapStart());l->SetComputeRoot32BitConstants(1,22,&k,0);l->SetPipelineState(ps[i][z].Get());l->Dispatch((a+7)/8,(b+7)/8,1);go();};
   auto wc2=mk(w,h,F4);
   srv(tc.Get());srv(td.Get());srv(tm.Get());srv(wc2.Get());srv(rsu.Get());uav(wc.Get());uav(wm.Get());uav(wd.Get());uav(out.Get());
   run(0,w,h);run(1,w,h);o[0][z]=get(wc.Get(),4);o[1][z]=get(wm.Get(),2);o[2][z]=get(wd.Get(),1);
   if(!z){warpedRef=o[0][0];res=warpedRef;for(size_t i=0;i<res.size();++i)res[i]+=.1f*cosf(float(i/4%w)*.02f);}
   put(wc2.Get(),warpedRef,4);put(rsu.Get(),res,4);run(2,W,H);o[3][z]=get(out.Get(),4);}
  const char*nm[4]={"warped colour","warped motion","warped depth","unwarped"};
  auto cmp=[&](const char*who,const float*a,const std::vector<float>&b,const char*n,float tol){double mx=0;size_t bad=0;for(size_t j=0;j<b.size();++j){double x=fabs(double(a[j])-b[j]);if(!(x<=tol))++bad;if(x>mx)mx=x;}bool ok=bad<=b.size()/1000;printf("preset %d %-14s %-34s %s (max %.3g, off %zu of %zu)\n",mode,n,who,ok?"ok":"WRONG",mx,bad,b.size());return ok;};
  for(int i=0;i<4;++i){float tol=i==1?2e-3f:2e-4f;if(write){FILE*f=fopen("fov_ref.bin",mode==1&&!i?"wb":"ab");fwrite(o[i][0].data(),4,o[i][0].size(),f);fclose(f);}
   if(at+o[i][0].size()<=ref.size())shipped&=cmp("shipped DXBC, against Windows",&ref[at],o[i][0],nm[i],tol);at+=o[i][0].size();
   local&=cmp("system's compiler, against shipped",o[i][0].data(),o[i][1],nm[i],tol);old&=cmp("the old HLSL here, against shipped",o[i][0].data(),o[i][2],nm[i],tol);}
 }
 printf("RESULT shipped DXBC: %s; HLSL through this system's D3DCompile: %s; the old HLSL: %s\n",ref.empty()?"no reference":shipped?"OK":"WRONG",local?"OK":"WRONG",old?"OK":"WRONG");
}
