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

template<class Canvas>
bool draw_media(Canvas &c,const uint8_t *src,int w,int h,
                int cx,int cy,int box_w,int box_h,bool round) {
  if(!src||w<1||h<1||box_w<1||box_h<1)return false;
  const bool wide=round&&w>h;
  const int scale=wide?((box_w<<16)/w):round?std::max((box_w<<16)/w,(box_h<<16)/h)
                       :std::min((box_w<<16)/w,(box_h<<16)/h);
  const int dw=round?box_w:std::max(1,(w*scale+32768)>>16);
  const int dh=round&&!wide?box_h:std::max(1,(h*scale+32768)>>16);
  const int left=cx-dw/2, top=cy-dh/2;
  const int xa=std::max(c.x(),left),xb=std::min(c.x()+c.width(),left+dw);
  const int ya=std::max(c.y(),top),yb=std::min(c.y()+c.height(),top+dh);
  if(xa>=xb||ya>=yb)return true;
  const int step=int((1LL<<32)/scale);
  auto sample=[&](int i){return uint16_t(src[i*2]|(uint16_t(src[i*2+1])<<8));};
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
      if(round){
        // Open toward the rim on both sides. Stay inside the wide frame.
        const int inset=(box_h-std::abs(dy))*2-224+std::min(52,dx*dx/700);
        if(inset<=0){*out=0x4200;continue;}
        if(inset<44){
          const unsigned v=(inset*32+22)/44;
          alpha=(v*v*(96-2*v)+512)>>10;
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
