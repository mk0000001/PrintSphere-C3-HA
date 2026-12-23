#pragma once
#include <cmath>
#include <cstdint>
#include <string_view>

namespace printsphere {

// The companion publishes phase, number and session in ONE HA attribute. Never
// combine independently delivered state/phase values, or use FTP thumbnail %.
struct DownloadSample {
  enum class Phase : uint8_t { INVALID, PREPARE, INACTIVE, UNAVAILABLE };
  Phase phase{Phase::INVALID};
  int16_t percent{-1};
  uint32_t session{0};
};

inline DownloadSample parse_download(std::string_view raw) {
  DownloadSample out;
  if(raw.size()>80||raw.substr(0,3)!="v1|")return out;
  const size_t a=raw.find('|',3),b=a==raw.npos?raw.npos:raw.find('|',a+1);
  if(a==raw.npos||b==raw.npos||raw.find('|',b+1)!=raw.npos)return out;
  const auto phase=raw.substr(3,a-3),value=raw.substr(a+1,b-a-1),session=raw.substr(b+1);
  const size_t dash=session.find('-');
  if(session.empty()||session.size()>48||dash==0||dash==session.npos||dash+1==session.size())return out;
  uint32_t hash=2166136261U;
  for(size_t i=0;i<session.size();++i){
    const char c=session[i];
    if(i<dash&&!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return out;
    if(i>dash&&!((c>='0'&&c<='9')||(c>='a'&&c<='z')))return out;
    hash=(hash^static_cast<uint8_t>(c))*16777619U;
  }
  if(phase=="prepare")out.phase=DownloadSample::Phase::PREPARE;
  else if(phase=="inactive")out.phase=DownloadSample::Phase::INACTIVE;
  else if(phase=="unavailable")out.phase=DownloadSample::Phase::UNAVAILABLE;
  else return DownloadSample{};
  if(value!="-"){
    if(out.phase!=DownloadSample::Phase::PREPARE||value.empty()||value.size()>3)return DownloadSample{};
    int n=0;
    for(char c:value){if(c<'0'||c>'9')return DownloadSample{};n=n*10+c-'0';}
    if(n>100)return DownloadSample{};
    out.percent=static_cast<int16_t>(n);
  }
  out.session=hash?hash:1U;
  return out;
}

struct DownloadView {
  bool preparing{false};
  bool verified{false};
  int16_t percent{-1};
  uint32_t session{0};
  bool operator==(const DownloadView &b)const{
    return preparing==b.preparing&&verified==b.verified&&percent==b.percent&&session==b.session;
  }
  bool operator!=(const DownloadView &b)const{return !(*this==b);}
  float target()const{return preparing&&verified&&percent>=0?static_cast<float>(percent):NAN;}
};
} // namespace printsphere
