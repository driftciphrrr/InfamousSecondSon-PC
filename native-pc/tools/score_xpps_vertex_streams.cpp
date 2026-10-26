#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <vector>

namespace {
struct Row { std::uint32_t id, offset, size; };
struct Hit {
    double score, edge, shuffled, ratio, degenerate;
    std::uint32_t row, start, stride, position_offset;
    std::string format;
};

std::uint32_t U32(const std::vector<std::uint8_t>& b, std::size_t p) {
    return std::uint32_t(b[p]) | (std::uint32_t(b[p+1]) << 8) |
           (std::uint32_t(b[p+2]) << 16) | (std::uint32_t(b[p+3]) << 24);
}
std::uint16_t U16(const std::vector<std::uint8_t>& b, std::size_t p) {
    return std::uint16_t(b[p]) | (std::uint16_t(b[p+1]) << 8);
}
std::uint64_t Number(const wchar_t* s) {
    return std::wcstoull(s, nullptr, 0);
}
float Half(std::uint16_t h) {
    const unsigned sign = (h >> 15) & 1, exponent = (h >> 10) & 31, mantissa = h & 1023;
    if (exponent == 0) return std::ldexp(static_cast<float>(mantissa), -24) * (sign ? -1.0f : 1.0f);
    if (exponent == 31) return mantissa ? std::numeric_limits<float>::quiet_NaN()
                                        : (sign ? -INFINITY : INFINITY);
    const float value = std::ldexp(1.0f + static_cast<float>(mantissa) / 1024.0f,
                                   static_cast<int>(exponent) - 15);
    return sign ? -value : value;
}
enum class Format { S16, U16, F16, F32 };
const char* FormatName(Format f) {
    switch (f) {
    case Format::S16: return "snorm16x3";
    case Format::U16: return "unorm16x3";
    case Format::F16: return "float16x3";
    default: return "float32x3";
    }
}
float Component(const std::vector<std::uint8_t>& b, std::size_t p, Format f) {
    if (f == Format::S16) return static_cast<std::int16_t>(U16(b,p)) / 32767.0f;
    if (f == Format::U16) return U16(b,p) / 65535.0f;
    if (f == Format::F16) return Half(U16(b,p));
    float x; std::memcpy(&x, b.data()+p, sizeof(x)); return x;
}
double LengthSquared(const std::array<float,3>& a, const std::array<float,3>& b) {
    const double x=a[0]-b[0], y=a[1]-b[1], z=a[2]-b[2];
    return x*x+y*y+z*z;
}
bool Better(const Hit& a, const Hit& b) { return a.score < b.score; }

int Run(int argc, wchar_t** argv) {
    if (argc < 5) {
        std::wcerr << L"Usage: score_xpps_vertex_streams.exe <resource.xpps> <row> <index-offset> <index-count>\n";
        return 2;
    }
    const std::uint64_t row_arg=Number(argv[2]), index_offset=Number(argv[3]), index_count=Number(argv[4]);
    if (row_arg > 100000 || index_count < 3 || index_count % 3 || index_count > 3'000'000) {
        std::wcerr << L"Invalid row or index count.\n"; return 2;
    }
    std::ifstream file(argv[1], std::ios::binary);
    if (!file) { std::wcerr << L"Cannot open input resource.\n"; return 2; }
    file.seekg(0, std::ios::end);
    const auto file_size=file.tellg();
    if (file_size < 0xB4 || file_size > 256LL*1024*1024) {
        std::wcerr << L"Resource is too small or exceeds the 256 MiB safety limit.\n"; return 2;
    }
    std::vector<std::uint8_t> data(static_cast<std::size_t>(file_size));
    file.seekg(0); file.read(reinterpret_cast<char*>(data.data()), file_size);
    if (!file || std::memcmp(data.data(), "KCAP", 4) != 0) {
        std::wcerr << L"Resource is not a complete KCAP probe file.\n"; return 2;
    }
    const std::uint32_t table=U32(data,0x1c), row_count=U32(data,0xb0);
    const std::uint64_t table_end=std::uint64_t(table)+std::uint64_t(row_count)*12;
    if (table_end > data.size() || row_arg >= row_count) {
        std::wcerr << L"Candidate table or requested row is out of bounds.\n"; return 2;
    }
    const std::size_t ir=table+static_cast<std::size_t>(row_arg)*12;
    const std::uint32_t index_length=U32(data,ir+4), index_base=U32(data,ir+8);
    if (index_base<table_end || std::uint64_t(index_base)+index_length>data.size() ||
        index_offset+index_count*2>index_length) {
        std::wcerr << L"Index row or selected run is out of bounds.\n"; return 2;
    }
    std::vector<std::uint16_t> indices(index_count);
    std::uint32_t vertex_count=0;
    for (std::size_t i=0;i<indices.size();++i) {
        indices[i]=U16(data,index_base+index_offset+i*2);
        vertex_count=std::max(vertex_count,std::uint32_t(indices[i])+1);
    }
    if (vertex_count<3 || vertex_count>4096) {
        std::wcerr << L"Index run implies an unsafe vertex count.\n"; return 2;
    }
    std::vector<std::array<std::uint16_t,3>> tris(indices.size()/3);
    for (std::size_t i=0;i<tris.size();++i) tris[i]={indices[i*3],indices[i*3+1],indices[i*3+2]};
    std::mt19937 rng(0x5345434f);
    std::array<std::vector<std::array<std::uint16_t,3>>,2> shuffled;
    for (auto& s:shuffled) { auto temp=indices; std::shuffle(temp.begin(),temp.end(),rng);
        s.resize(tris.size()); for(std::size_t i=0;i<tris.size();++i)s[i]={temp[i*3],temp[i*3+1],temp[i*3+2]}; }

    std::vector<Row> rows;
    std::uint64_t skipped=0;
    for(std::uint32_t r=0;r<row_count;++r){const auto p=table+std::size_t(r)*12; const auto n=U32(data,p+4),o=U32(data,p+8);
        if(o<table_end||!n||std::uint64_t(o)+n>data.size())continue;
        if(n>128u*1024u*1024u){++skipped;continue;} rows.push_back({r,o,n});}
    std::vector<Hit> best; std::uint64_t evaluated=0;
    std::array<std::array<float,3>,4096> points{};
    const std::array<Format,4> formats={Format::S16,Format::U16,Format::F16,Format::F32};
    for(std::size_t ri=0;ri<rows.size();++ri){
        const auto row=rows[ri]; std::wcerr<<L"Scoring candidate row "<<row.id<<L" ("<<ri+1<<L"/"<<rows.size()<<L")\r";
        for(const auto fmt:formats){const std::uint32_t width=fmt==Format::F32?12:6, alignment=fmt==Format::F32?4:2;
            for(std::uint32_t stride=6;stride<=40;++stride){if(stride<width||stride%alignment)continue;
                for(std::uint32_t po=0;po+width<=stride;po+=alignment){
                    const std::uint64_t extent=std::uint64_t(vertex_count-1)*stride+po+width;
                    if(extent>row.size)continue;
                    const std::uint64_t first=(row.offset+alignment-1)/alignment*alignment;
                    const std::uint64_t last=std::uint64_t(row.offset)+row.size-extent;
                    for(std::uint64_t record=first;record<=last;record+=alignment){++evaluated;
                        std::array<float,3> lo={INFINITY,INFINITY,INFINITY},hi={-INFINITY,-INFINITY,-INFINITY};
                        bool finite=true;
                        for(std::uint32_t v=0;v<vertex_count;++v)for(int a=0;a<3;++a){
                            const float x=Component(data,record+std::uint64_t(v)*stride+po+a*(fmt==Format::F32?4:2),fmt);
                            points[v][a]=x; finite&=std::isfinite(x); lo[a]=std::min(lo[a],x); hi[a]=std::max(hi[a],x);}
                        if(!finite)continue;
                        std::array<float,3> span{}; for(int a=0;a<3;++a){span[a]=hi[a]-lo[a];if(!(span[a]>1e-12f))finite=false;}
                        if(!finite)continue;
                        for(auto& p:points)for(int a=0;a<3;++a)p[a]=(p[a]-lo[a])/span[a];
                        auto metrics=[&](const auto& faces){double sum=0,sq=0;std::size_t n=0;double deg=0;
                            for(const auto& t:faces){const auto& a=points[t[0]];const auto& b=points[t[1]];const auto& c=points[t[2]];
                                const double e0=LengthSquared(a,b),e1=LengthSquared(b,c),e2=LengthSquared(c,a);sum+=e0+e1+e2;sq+=e0*e0+e1*e1+e2*e2;n+=3;
                                const double ux=b[0]-a[0],uy=b[1]-a[1],uz=b[2]-a[2],vx=c[0]-a[0],vy=c[1]-a[1],vz=c[2]-a[2];
                                const double cx=uy*vz-uz*vy,cy=uz*vx-ux*vz,cz=ux*vy-uy*vx;
                                if(0.25*(cx*cx+cy*cy+cz*cz)<=1e-14)deg+=1;}
                            const double mean=sum/n, cv=std::sqrt(std::max(0.0,sq/n-mean*mean))/std::max(mean,1e-12);
                            return std::array<double,3>{mean,cv,deg/faces.size()};};
                        const auto actual=metrics(tris); std::array<double,2> random_means{};
                        for(int s=0;s<2;++s)random_means[s]=metrics(shuffled[s])[0];
                        const double random=(random_means[0]+random_means[1])*0.5;
                        if(!(random>1e-8))continue;const double ratio=actual[0]/random;
                        const double score=ratio+0.10*actual[1]+2.0*actual[2];
                        if(!std::isfinite(score))continue;
                        Hit hit{score,actual[0],random,ratio,actual[2],row.id,static_cast<std::uint32_t>(record),stride,po,FormatName(fmt)};
                        if(best.size()<10||score<best.back().score){best.push_back(hit);std::sort(best.begin(),best.end(),Better);if(best.size()>10)best.pop_back();}
                    }
                }
            }
        }
    }
    std::wcerr<<L"\n";
    std::cout<<"Read-only exhaustive candidate-row search: "<<data.size()<<" file bytes; "<<rows.size()<<" rows ("<<skipped<<" oversized skipped).\n";
    std::cout<<"Index run row "<<row_arg<<" +0x"<<std::hex<<index_offset<<std::dec<<", "<<index_count<<" values, "<<tris.size()<<" triangles, max index "<<vertex_count-1<<".\n";
    std::cout<<"Evaluated "<<evaluated<<" aligned layout guesses; lower score is better.\n";
    if(tris.size()<20)std::cout<<"WARNING: fewer than 20 triangles; the ranking is statistically weak.\n";
    std::cout<<"score = actual/shuffled mean-squared-edge ratio + edge-variation and degeneracy penalties (2 shuffles)\n";
    for(const auto& h:best)std::cout<<" score="<<h.score<<" row="<<h.row<<" vertexStart=0x"<<std::hex<<h.start<<std::dec<<" stride="<<h.stride<<" positionOffset="<<h.position_offset<<" format="<<h.format<<" edge="<<h.edge<<" shuffled="<<h.shuffled<<" ratio="<<h.ratio<<" degenerate="<<h.degenerate*100<<"%\n";
    std::cout<<"The row-table and index-run hypotheses remain unverified; no data was written.\n";
    return 0;
}
}

int wmain(int argc,wchar_t** argv){return Run(argc,argv);}
