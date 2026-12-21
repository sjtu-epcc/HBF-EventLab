#include "hbf_eventlab/gpu/hbm_cache.hpp"
#include <algorithm>
#include <charconv>
#include <istream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>

namespace hbf_eventlab::hbm {
namespace {
U number(const std::string& key, const std::string& value) {
    U n{};
    auto end = value.data() + value.size();
    auto r = std::from_chars(value.data(), end, n);
    if (r.ec != std::errc{} || r.ptr != end)
        throw std::invalid_argument(key + "=" + value);
    return n;
}
U ratio(const std::string& s) {
    if (s=="0" || s=="1") return number("ratio",s)*Config::scale;
    if (s.size()<3 || s.size()>11 || s[1]!='.' || (s[0]!='0' && s[0]!='1'))
        throw std::invalid_argument("invalid hbm_cache_ratio="+s);
    return (s[0]-'0')*Config::scale + number("ratio",s.substr(2)+std::string(11-s.size(),'0'));
}
std::string trim(std::string s) {
    auto first=s.find_first_not_of(" \t\r");
    return first==std::string::npos ? "" : s.substr(first,s.find_last_not_of(" \t\r")-first+1);
}
}
Config read_config(std::istream& input) {
    Config c;
    std::map<std::string,U*> fields{
        {"total_bytes",&c.total_bytes},{"line",&c.line},{"ways",&c.ways},{"seed",&c.seed},
        {"tag_cycles",&c.tag_cycles},{"tags_per_cycle",&c.tags_per_cycle},{"mshrs",&c.mshrs},
        {"concurrent_fills",&c.concurrent_fills},{"fill_queue",&c.fill_queue},
        {"request_queue",&c.request_queue},{"bytes_per_cycle",&c.bytes_per_cycle}};
    std::set<std::string> seen;
    for (std::string row; std::getline(input,row);) {
        row=trim(row.substr(0,row.find('#')));
        if (row.empty()) continue;
        auto eq=row.find('=');
        auto k=trim(row.substr(0,eq)), v=trim(row.substr(eq+1));
        if (eq==std::string::npos || !seen.insert(k).second)
            throw std::invalid_argument("invalid or duplicate setting: "+row);
        if (fields.count(k)) *fields.at(k)=number(k,v);
        else if (k=="hbm_cache_ratio") c.ratio=ratio(v);
        else if (k=="replacement" && v=="lru") c.replacement=Replacement::lru;
        else if (k=="replacement" && v=="fifo") c.replacement=Replacement::fifo;
        else if (k=="replacement" && v=="random") c.replacement=Replacement::random;
        else if (k=="mapping" && v=="modulo") c.mapping=Mapping::modulo;
        else if (k=="mapping" && v=="xor") c.mapping=Mapping::xor_fold;
        else if (k=="tag" && v=="sram") c.tag=Tag::sram;
        else if (k=="tag" && v=="hbm") c.tag=Tag::hbm;
        else if (k=="miss" && v=="forward") c.miss=Miss::forward;
        else if (k=="miss" && v=="reread") c.miss=Miss::reread;
        else if (k=="clear_each_kernel" && (v=="0" || v=="1")) c.clear_each_kernel=v=="1";
        else throw std::invalid_argument("unknown setting or value: "+row);
    }
    if (!input.eof()) throw std::runtime_error("cannot read cache configuration");
    layout(c,0);
    return c;
}
Layout layout(const Config& c, U required) {
    if (!c.total_bytes || c.total_bytes%32 || c.ratio>Config::scale)
        throw std::invalid_argument("HBM requires positive 32B-aligned total_bytes and ratio in [0,1]");
    if (c.line<128 || c.line>65536 || (c.line&(c.line-1)) || !c.ways || c.ways>65536)
        throw std::invalid_argument("line must be power of two 128..65536, ways 1..65536");
    if (!c.tags_per_cycle || !c.mshrs || !c.concurrent_fills || !c.fill_queue ||
        !c.request_queue || c.bytes_per_cycle<32 || c.bytes_per_cycle%32 ||
        c.tag_cycles>std::numeric_limits<std::uint32_t>::max())
        throw std::invalid_argument("invalid HBM controller limits or bandwidth (32B units)");
    Layout l{};
    l.region=c.total_bytes/Config::scale*c.ratio + c.total_bytes%Config::scale*c.ratio/Config::scale;
    l.ordinary=c.total_bytes-l.region;
    if (required>l.ordinary) {
        std::ostringstream error;
        error<<"ordinary HBM required="<<required<<" available="<<l.ordinary
             <<" total="<<c.total_bytes<<" ratio="<<double(c.ratio)/Config::scale;
        if (required<=c.total_bytes) error<<" max_ratio="<<1.L-static_cast<long double>(required)/c.total_bytes;
        else error<<" exceeds physical capacity even with cache disabled";
        throw std::invalid_argument(error.str());
    }
    if (!c.ratio) return l;
    // 16 bytes per entry (identity, validity and replacement state).
    // HBM set tags occupy whole 32-byte sectors. Align region start upwards.
    const U tags=c.tag==Tag::hbm ? (16*c.ways+31)/32*32 : 0;
    const U stride=c.line*c.ways+tags;
    l.sets=(l.region/32*32)/stride;
    if (!l.sets) throw std::invalid_argument("cache region too small for one set: available="+
        std::to_string(l.region)+" required="+std::to_string(stride));
    l.data=l.sets*c.ways*c.line;
    l.metadata=l.sets*(tags ? tags : 16*c.ways);
    l.padding=l.region-l.sets*stride;
    return l;
}
}
