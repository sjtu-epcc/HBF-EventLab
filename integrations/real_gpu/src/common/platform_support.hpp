#pragma once
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <link.h>
#endif
extern "C" {
#include <hash/sha256/sha256.h>
}
#include <nlohmann/json.hpp>
#include <array>
#include <filesystem>
#include <fstream>
#include <ostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace gpu_ra {
using Json = nlohmann::ordered_json;
namespace fs = std::filesystem;
inline void require(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}
inline std::string file_sha256(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    require(input.is_open(), "cannot read " + path.u8string());
    sha256_t state{};
    sha256_init(&state);
    std::vector<unsigned char> block(1024*1024);
    while (input) {
        input.read(reinterpret_cast<char*>(block.data()),block.size());
        const auto n=input.gcount();
        if (n) sha256_update(&state,block.data(),static_cast<std::size_t>(n));
    }
    require(input.eof() && !input.bad(),"file read error");
    std::array<unsigned char,32> digest{};
    sha256_final(&state,digest.data());
    const char digits[]="0123456789abcdef";
    std::string hex;
    for(auto b:digest) { hex+=digits[b>>4]; hex+=digits[b&15]; }
    return hex;
}
inline Json read_json(const fs::path& p) {
    std::ifstream f(p,std::ios::binary); require(f.is_open(),"cannot open " + p.u8string());
    return Json::parse(f);
}
inline void write_json(const fs::path& p, const Json& v) {
    std::ofstream f(p,std::ios::binary); f.exceptions(std::ios::badbit | std::ios::failbit);
    f<<v.dump(2)<<'\n'; f.close();
}
inline void new_directory(const fs::path& dir) {
    if (!dir.empty()) require(fs::create_directories(dir),"output directory already exists: "+dir.u8string());
}
enum class Module { executable, llama, cuda };
inline fs::path loaded_module(Module module = Module::executable) {
#ifdef _WIN32
    const wchar_t* name = module == Module::llama ? L"llama.dll" : module == Module::cuda ? L"ggml-cuda.dll" : nullptr;
    auto h=GetModuleHandleW(name);
    require(h!=nullptr,"Windows module is not loaded");
    std::vector<wchar_t> path(32768);
    DWORD n=GetModuleFileNameW(h,path.data(),DWORD(path.size()));
    require(n && n<path.size(),"cannot resolve loaded module");
    return std::wstring(path.data(),n);
#else
    if (module == Module::executable) return fs::canonical("/proc/self/exe");
    const char* name = module == Module::llama ? GPU_RA_LLAMA_SONAME : GPU_RA_CUDA_SONAME;
    void* handle = dlopen(name, RTLD_NOW | RTLD_NOLOAD);
    require(handle != nullptr, std::string("GPU_RA module is not loaded: ") + name);
    link_map* map = nullptr;
    const int status = dlinfo(handle, RTLD_DI_LINKMAP, &map);
    fs::path path = status == 0 && map && map->l_name ? map->l_name : "";
    dlclose(handle);
    require(!path.empty(), std::string("cannot resolve loaded module: ") + name);
    return fs::canonical(path);
#endif
}
#ifdef _WIN32
inline Json loaded_windows_modules() {
    Json modules=Json::object();
    for (const wchar_t* name : {L"llama.dll", L"ggml.dll", L"ggml-base.dll", L"ggml-cuda.dll", L"gpu-ra-activity.dll"}) {
        HMODULE module=GetModuleHandleW(name);
        if (!module) continue;
        std::vector<wchar_t> path(32768);
        DWORD length=GetModuleFileNameW(module,path.data(),static_cast<DWORD>(path.size()));
        require(length && length<path.size(),"cannot resolve Windows dependency");
        fs::path file(std::wstring(path.data(),length));
        modules[file.filename().u8string()]=file.u8string();
    }
    return modules;
}
inline int windows_main(int argc,wchar_t** wide,int (*command)(int,char**)) {
    std::vector<std::string> strings;
    strings.reserve(argc);
    for(int i=0;i<argc;++i) {
        const int size=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,wide[i],-1,nullptr,0,nullptr,nullptr);
        require(size>0,"invalid Windows command-line text");
        std::string utf8(size,char(0));
        require(WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,wide[i],-1,utf8.data(),size,nullptr,nullptr)==size,
                "cannot encode command line as UTF-8");
        utf8.pop_back();
        strings.push_back(std::move(utf8));
    }
    std::vector<char*> argv;
    for(auto& value:strings) argv.push_back(value.data());
    argv.push_back(nullptr);
    return command(argc,argv.data());
}
#endif

}
