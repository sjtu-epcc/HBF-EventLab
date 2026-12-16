#include "versioned_cuda.hpp"
#include "../common/configured_read_write.hpp"
#include <fstream>
#include <chrono>
#include <thread>

namespace gpu_ra::versioned {
using namespace rw;
using Json=nlohmann::json;
namespace {
struct Stream {
    cudaStream_t io=nullptr;
    cudaEvent_t fence=nullptr;
    void* pinned=nullptr;
    void init(Word size){
        cuda_ok(cudaStreamCreateWithFlags(&io,cudaStreamNonBlocking));
        cuda_ok(cudaEventCreateWithFlags(&fence,cudaEventDisableTiming));
        cuda_ok(cudaMallocHost(&pinned,size));
    }
    ~Stream(){
        if(io)cudaStreamSynchronize(io);
        if(pinned)cudaFreeHost(pinned);
        if(fence)cudaEventDestroy(fence);
        if(io)cudaStreamDestroy(io);
    }
};
void CUDART_CB hold_transfer(void*){
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
}
void demand(bool p,const char* error){if(!p)throw std::runtime_error(error);}
struct Region {
    ConfiguredReadWrite session;
    Word bytes,object,generation=0,input_bytes=0,output_bytes=0;
    Buffer staging,live,consumed;
    Stream stream;
    Consumer read;
    Region(const Json& j,Consumer c,Word n):session(read_media_settings(j.at("media")),j.value("pages",512)),
        bytes(n),object(j.at("object")),staging(n),live(n),consumed(n),read(c){
        session.add(object,j.at("base"),bytes);stream.init(bytes);
        cuda_ok(cudaMemset(live.ptr,0xa5,bytes));
    }
    bool valid(Word revision)const{
        return revision&&generation==revision&&revision==session.version(object);
    }
    bool update(const void* device,Word offset,Word count,Word previous,Word at){
        Bytes payload(count);
        cuda_ok(cudaMemcpy(payload.data(),device,count,cudaMemcpyDeviceToHost));input_bytes+=count;
        auto t=session.enqueue(object,offset,count,previous,at,std::move(payload));
        auto r=session.wait(t);
        if(!r.success)return false;
        generation=0;
        return true;
    }
    Json consume(Word expected,bool repeat,bool delayed){
        auto t=session.enqueue(object,0,bytes,expected,session.now());
        auto r=session.wait(t);
        demand(r.success&&r.bytes.size()==bytes&&expected==session.version(object),"missing version");
        bool waiting=false;
        if(!repeat){
            generation=0;
            std::copy(r.bytes.begin(),r.bytes.end(),static_cast<unsigned char*>(stream.pinned));
            if(delayed)cuda_ok(cudaLaunchHostFunc(stream.io,hold_transfer,nullptr));
            cuda_ok(cudaMemcpyAsync(live.ptr,stream.pinned,bytes,cudaMemcpyHostToDevice,stream.io));
            cuda_ok(cudaEventRecord(stream.fence,stream.io));
            auto status=cudaEventQuery(stream.fence);
            if(status==cudaErrorNotReady)waiting=true;
            else cuda_ok(status);
            demand(!valid(expected),"publication before fence");
            cuda_ok(cudaEventSynchronize(stream.fence));
            output_bytes+=bytes;generation=expected;
        }
        demand(valid(expected),"stale release");
        cuda_ok(cudaMemset(consumed.ptr,0xd3,bytes));
        read(live.ptr,consumed.ptr,unsigned(bytes),generation,expected,t);
        cuda_ok(cudaDeviceSynchronize());
        Bytes actual(bytes);
        cuda_ok(cudaMemcpy(actual.data(),consumed.ptr,bytes,cudaMemcpyDeviceToHost));
        demand(actual==r.bytes,"consumer mismatch");
        return {{"ticket",t},{"tick",r.tick},{"version",expected},{"reused",repeat},{"copy_pending",waiting}};
    }
};
}
int serve(const char* path,const char* output,const char* frontend,Consumer execute){
    Json j;std::ifstream(path)>>j;
    demand(j.at("contract")=="versioned_region_v2"&&j.at("frontend")==frontend,"wrong explicit contract");
    Word n=j.at("bytes");
    demand(n&&n%4096==0&&n<=65535ull*4096,"whole-page GPU binding required");
    Region region(j,execute,n);
    Json log=Json::array();
    for(const auto& step:j.at("updates")){
        Word expected=step.at("expected"),off=step.at("offset");
        std::ifstream in(step.at("file").get<std::string>(),std::ios::binary|std::ios::ate);
        demand(in&&in.tellg()>0&&Word(in.tellg())<=n,"invalid producer size");
        Bytes payload(static_cast<std::size_t>(in.tellg()));in.seekg(0);
        in.read(reinterpret_cast<char*>(payload.data()),payload.size());demand(bool(in),"short producer");
        cuda_ok(cudaMemcpy(region.staging.ptr,payload.data(),payload.size(),cudaMemcpyHostToDevice));
        if(expected)demand(region.valid(expected),"missing previous generation");
        demand(region.update(region.staging.ptr,off,payload.size(),expected,region.session.now()),"write rejected");
        demand(!region.valid(expected)&&!region.valid(expected+1),"premature generation");
        auto next=expected+1;
        auto result=region.consume(next,false,step.value("delay",false));
        auto again=region.consume(next,true,false);
        Bytes data(n);
        cuda_ok(cudaMemcpy(data.data(),region.consumed.ptr,n,cudaMemcpyDeviceToHost));
        auto file=std::string(output)+".v"+std::to_string(next);
        std::ofstream out(file,std::ios::binary);out.write(reinterpret_cast<const char*>(data.data()),data.size());
        out.close();demand(bool(out),"cannot save consumption evidence");
        result["repeat"]=again;result["revoked"]=expected;
        log.push_back(result);
    }
    auto c=region.session.media().counters();
    region.session.close();
    Json result={{"frontend",frontend},{"reads",log},{"d2h_payload",region.input_bytes},{"h2d_payload",region.output_bytes},
        {"programs",c.programmed},{"erases",c.erased},{"missing",c.missing},{"failed",c.failed},
        {"selected_bytes",c.nand_bytes+c.cache_bytes+c.pending_bytes}};
    std::ofstream out(output);out<<result.dump(2);out.close();demand(bool(out),"cannot save result");
    return 0;
}
}
