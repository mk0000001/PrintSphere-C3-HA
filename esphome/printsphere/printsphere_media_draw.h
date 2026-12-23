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
struct CameraLines {
  uint16_t rows[2][234];
  uint16_t taps[234];
};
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
  static CameraLines cache;
  const bool fast=wide&&w==152&&h==96&&box_w==234&&box_h==234;
  int tags[2]={-1,-1};
  if(fast){
    for(int x=xa;x<xb;++x){
      const int u=std::clamp(((w-1)<<15)+(2*(x-cx)+1)*step/2,0,(w-1)<<16);
      cache.taps[x-xa]=u>>11;
    }
  }
  auto scanline=[&](int offset){
    const int row=offset/152, slot=row&1;
    auto *dest=cache.rows[slot];
    if(tags[slot]!=row){
      tags[slot]=row;
      for(int i=0;i<xb-xa;++i){
        const unsigned tap=cache.taps[i];
        const int idx=offset+(tap>>5);
        // The fixed aperture samples only the inner 121 of 152 columns.
        dest[i]=media_mix(sample(idx),sample(idx+1),tap&31);
      }
    }
    return dest;
  };
  for(int y=ya;y<yb;++y) {
    int dy=2*(y-cy)+1;
    const int v=std::clamp(((h-1)<<15)+dy*step/2,0,(h-1)<<16);
    const int j=(v>>16)*w,k=std::min(j+w,(h-1)*w);
    if(fast&&std::abs(dy)>=CAMERA_HEIGHT)continue;
    const auto *r0=fast?scanline(j):nullptr;
    const auto *r1=fast?scanline(k):nullptr;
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
      if(fast){
        uint16_t p=media_mix(r0[x-xa],r1[x-xa],(v>>11)&31);
        if(alpha<32)p=media_mix(0x0042,p,alpha);
        *out=__builtin_bswap16(p);
        continue;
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
