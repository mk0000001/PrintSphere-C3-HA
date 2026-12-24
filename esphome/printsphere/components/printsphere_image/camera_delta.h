#pragma once
#include <cstddef>
#include <cstdint>

namespace printsphere_wire {
// Incremental delta decoder. The previous frame is owned by the worker
// until full-frame CRC validation. A failed burst discards the entire buffer.
struct Changes {
  // Source extents per row, exclusive right bound. Empty rows end at zero.
  uint8_t first[96]{},end[96]{};
  bool valid=false;
  void mark(unsigned pos){
    const unsigned y=pos/152,x=pos%152;
    if(!end[y] || x<first[y])first[y]=x;
    if(x>=end[y])end[y]=x+1;
  }
};
struct Delta {
  Changes *changes=nullptr;
  uint8_t entries[190*3], literal[3];
  unsigned count=191, have=0, left=0, pos=0;
  static constexpr unsigned pixels=152*96;
  bool apply(uint8_t *dst, const uint8_t *op){
    pos+=op[0];
    if(pos>=pixels)return false;
    if(changes)changes->mark(pos);
    auto *p=dst+2*pos++;
    const uint16_t value=uint16_t(p[0]+(p[1]<<8)+op[1]+(op[2]<<8));
    p[0]=uint8_t(value);p[1]=uint8_t(value>>8);
    return true;
  }
#if defined(__GNUC__) && !defined(__clang__)
  __attribute__((optimize("O3")))
#endif
  bool feed(uint8_t *dst,const uint8_t *src,size_t n){
    for(size_t i=0;i<n;++i){
      const unsigned c=src[i];
      if(count==191){
        if(c>190)return false;
        count=c;
      }else if(have<3*count)entries[have++]=c;
      else if(left){
        literal[3-left]=c;
        if(!--left && !apply(dst,literal))return false;
      }else if(c<count){
        if(!apply(dst,entries+c*3))return false;
      }else if(c==255)left=3;
      else if(c>=190){
        pos+=c-189;
        if(pos>pixels)return false;
      }else return false;
    }
    return true;
  }
  bool complete()const{return count<=190 && have==3*count && !left;}
};
}
