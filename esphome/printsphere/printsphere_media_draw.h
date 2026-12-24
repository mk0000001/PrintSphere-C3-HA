#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace printsphere {
// Source is the little-endian RGB565 RuntimeImage. Blend directly into
// the current SPI strip, never allocate a second screen-sized buffer.
inline uint16_t media_mix(uint16_t a,uint16_t b,unsigned t) {
  constexpr uint32_t mask=0x07e0f81f;
  const uint32_t x=(uint32_t(a)|(uint32_t(a)<<16))&mask;
  const uint32_t y=(uint32_t(b)|(uint32_t(b)<<16))&mask;
  const uint32_t v=(x+(((y-x)*t)>>5))&mask;
  return uint16_t(v|(v>>16));
}

// Distance from the centre shelf into its curved shoulders, in quarter pixels.
inline int shoulder(int dx) {
  const int u=std::clamp(std::abs(dx)-62,0,68);
  return (u*u*(204-2*u)*104+157216)/314432;
}

template<class Canvas>
void media_hud(Canvas &c) {
  for(int y=c.y();y<c.y()+c.height();++y){
    const bool upper=y<120;
    if(y<9 || (y>50 && y<178) || y>232)continue;
    for(int x=std::max(54,c.x());x<std::min(186,c.x()+c.width());++x){
      const int dx=2*x-239;
      if(dx*dx+(2*y-239)*(2*y-239)>222*222)continue;
      const int inside=(upper?50-y:y-180)*4-shoulder(std::max(0,std::abs(dx)-16))-dx*dx/650;
      if(inside<0)continue;
      auto &v=c.data565()[(y-c.y())*c.width()+x-c.x()];
      if(inside>=8)v=0x4200;
      else {
        const uint16_t p=media_mix(__builtin_bswap16(v),0x0042,inside*4);
        v=__builtin_bswap16(p);
      }
    }
  }
}

// One symmetric camera aperture. Outer columns open out to the circular rim.
constexpr int camera_inset(int ax,int ay) {
  const int wing=ax>78?ax-78:0;
  return 250-2*ay+wing*wing/34;
}

// First visible pixel row, calculated from the same mask as the renderer.
// Only the outermost pixel in each row can extend the required height.
constexpr int camera_span() {
  int ax=1;
  for(int ay=233;ay>0;ay-=2){
    while((ax+2)*(ax+2)+ay*ay<=234*234)ax+=2;
    if(camera_inset(ax,ay)>0)return ay+1;
  }
  return 234;
}
constexpr int CAMERA_HEIGHT=camera_span();
static_assert(CAMERA_HEIGHT==186,"Keep both camera status islands fixed");

// Reuse the horizontal blend across adjacent scanlines, keyed by source
// row parity. The tag is strip-local, so no pixels survive a frame change.
// One cooperative renderer owns this scratch space. No extra task stack.
// The projection is constant for native 152x96 video. Tabulate it in
// flash, using exactly the same 16.16 rounding as the generic path.
constexpr int camera_step=int((1LL<<32)/(((186<<16)+95)/96));
constexpr int camera_coord(int x,int n){
  return std::clamp(((n-1)<<15)+(2*x-239)*camera_step/2,0,(n-1)<<16);
}
struct CameraMap {
  uint16_t taps[240]{};
  struct Row {uint16_t v;uint8_t edge,solid;};
  Row rows[240]{};
  constexpr CameraMap(){
    for(int i=0;i<240;++i){
      taps[i]=camera_coord(i,152)>>11;
      const int dy=i<120?239-2*i:2*i-239;
      int edge=0,solid=0;
      while(edge<120 && (239-2*edge)*(239-2*edge)+dy*dy>234*234)++edge;
      solid=edge;
      if(dy<=114)solid=120;
      else while(solid<120 && camera_inset(239-2*solid,dy)>=18)++solid;
      rows[i]={uint16_t(camera_coord(i,96)>>11),uint8_t(edge),uint8_t(solid)};
    }
  }
};
inline constexpr CameraMap video_map{};
// Project the dirty source rows through BOTH taps of the bilinear filter.
// Clip only to the round rim. A band may also contain unchanged HUD pixels.
struct VideoWindow {int x,y,w,h;};
template<class ChangeMap>
inline VideoWindow video_window(int band,const ChangeMap &changes){
  const int top=27+31*band;
  int x0=240,x1=0,y0=240,y1=0;
  for(int y=top;y<top+31;++y){
    const auto row=video_map.rows[y];
    int left=row.edge,right=240-left;
    if(changes.valid){
      int lo=152,hi=0;
      for(int r=row.v>>5;r<=std::min(95,(row.v>>5)+1);++r){
        if(!changes.end[r])continue;
        lo=std::min<int>(lo,changes.first[r]);hi=std::max<int>(hi,changes.end[r]);
      }
      if(!hi)continue;
      while(left<right && (video_map.taps[left]>>5)+1<lo)++left;
      while(right>left && (video_map.taps[right-1]>>5)>=hi)--right;
    }
    if(left>=right)continue;
    x0=std::min(x0,left);x1=std::max(x1,right);y0=std::min(y0,y);y1=y+1;
  }
  if(x1<=x0)return {0,0,0,0};
  // Even widths let the SPI driver use whole 32-bit words.
  x0&=~1;x1=(x1+1)&~1;
  return {x0,y0,x1-x0,y1-y0};
}
inline uint32_t expanded(uint16_t v){
  return (uint32_t(v)|(uint32_t(v)<<16))&0x07e0f81fU;
}
inline uint32_t blend_lanes(uint32_t a,uint32_t b,unsigned t){
  return (a+(((b-a)*t)>>5))&0x07e0f81fU;
}
template<class Canvas>
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O3")))
#endif
bool draw_video(Canvas &c,const uint8_t *src,int xa,int xb,int ya,int yb){
  static uint32_t lines[2][240];
  int tags[2]={-1,-1};
  auto line=[&](int row){
    const int slot=row&1;
    auto *dst=lines[slot];
    if(tags[slot]==row)return dst;
    tags[slot]=row;
    const auto *p=src+row*304;
    // The source is a byte array. byte loads permit unaligned host test data.
    for(int x=xa;x<xb;++x){
      const unsigned u=video_map.taps[x];
      const auto *q=p+2*(u>>5);
      const uint16_t a=q[0]|(q[1]<<8),b=q[2]|(q[3]<<8);
      dst[x]=blend_lanes(expanded(a),expanded(b),u&31);
    }
    return dst;
  };
  for(int y=std::max(27,ya);y<std::min(213,yb);++y){
    const auto m=video_map.rows[y];
    const int left=std::max<int>(xa,m.edge),right=std::min(xb,240-m.edge);
    if(left>=right)continue;
    const auto *a=line(m.v>>5);
    const auto *b=line(std::min(95,(m.v>>5)+1));
    const unsigned f=m.v&31;
    auto *dst=c.data565()+(y-c.y())*c.width();
    const int dy=std::abs(2*y-239);
    auto pixel=[&](int x){
      const uint32_t v=blend_lanes(a[x],b[x],f);
      return uint16_t(v|(v>>16));
    };
    auto shoulder_pixel=[&](int x){
      const int dx=std::abs(2*x-239);
      const int inset=camera_inset(dx,dy);
      if(inset<=0)return;
      auto &out=dst[x-c.x()];
      if(inset<=4+std::max(0,dx-78)/12){out=0x6719;return;}
      const unsigned q=(inset*32+9)/18;
      out=__builtin_bswap16(media_mix(0x0042,pixel(x),(q*q*(96-2*q)+512)>>10));
    };
    // Each side has a solid wing and a short feathered inner shoulder.
    int x=left;
    for(;x<std::min<int>(right,m.solid);++x)dst[x-c.x()]=__builtin_bswap16(pixel(x));
    for(;x<std::min<int>(right,240-m.solid);++x)shoulder_pixel(x);
    for(;x<right;++x)dst[x-c.x()]=__builtin_bswap16(pixel(x));
  }
  return true;
}
template<class Canvas>
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O3")))
#endif
bool draw_media(Canvas &c,const uint8_t *src,int w,int h,
                int cx,int cy,int box_w,int box_h,bool round) {
  if(!src||w<1||h<1||box_w<1||box_h<1)return false;
  const bool wide=round&&w>h;
  const int scale=wide?std::max(((box_w<<16)+w-1)/w,
      (((box_h==234?CAMERA_HEIGHT:box_h)<<16)+h-1)/h):round?std::max((box_w<<16)/w,(box_h<<16)/h)
                       :std::min((box_w<<16)/w,(box_h<<16)/h);
  const int dw=round?box_w:std::max(1,(w*scale+32768)>>16);
  const int dh=round?box_h:std::max(1,(h*scale+32768)>>16);
  const int left=cx-dw/2, top=cy-dh/2;
  const int xa=std::max(c.x(),left),xb=std::min(c.x()+c.width(),left+dw);
  const int ya=std::max(c.y(),top),yb=std::min(c.y()+c.height(),top+dh);
  if(xa>=xb||ya>=yb)return true;
  const int step=int((1LL<<32)/scale);
  auto sample=[&](int i){return uint16_t(src[i*2]|(uint16_t(src[i*2+1])<<8));};
  if(wide&&w==152&&h==96&&box_w==234&&box_h==234&&cx==120&&cy==120)
    return draw_video(c,src,xa,xb,ya,yb);
  for(int y=ya;y<yb;++y) {
    int dy=2*(y-cy)+1;
    const int v=std::clamp(((h-1)<<15)+dy*step/2,0,(h-1)<<16);
    const int j=(v>>16)*w,k=std::min(j+w,(h-1)*w);
    auto *out=c.data565()+(y-c.y())*c.width()+xa-c.x();
    for(int x=xa;x<xb;++x,++out) {
      int dx=2*(x-cx)+1;
      if(round&&dx*dx+dy*dy>box_w*box_w)continue;
      // One mirrored contour for both edges, measured at pixel centres.
      // Keep the text patch rectangles in solid navy, even on bright frames.
      unsigned alpha=32;
      if(round && std::abs(dy)>114){
        const int inset=camera_inset(std::abs(dx),std::abs(dy));
        if(inset<=0)continue;
        // Use the existing track colour to keep the boundary visible even
        // when dark scene content would merge with the navy background.
        if(inset<=4+std::max(0,std::abs(dx)-78)/12){*out=0x6719;continue;}
        if(inset<18){
          const unsigned fade=(inset*32+9)/18;
          alpha=(fade*fade*(96-2*fade)+512)>>10;
        }
      }
      const int u=std::clamp(((w-1)<<15)+dx*step/2,0,(w-1)<<16);
      const int a=u>>16,b=std::min(a+1,w-1);
      const unsigned t=(u>>11)&31;
      uint16_t p=media_mix(media_mix(sample(j+a),sample(j+b),t),
                           media_mix(sample(k+a),sample(k+b),t),(v>>11)&31);
      if(alpha<32)p=media_mix(0x0042,p,alpha);
      *out=uint16_t((p>>8)|(p<<8));
    }
  }
  return true;
}
}  // namespace printsphere
