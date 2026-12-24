#include "../printsphere_media_draw.h"
#include "../components/printsphere_image/camera_delta.h"
#include <random>
#include "../printsphere_assets.h"
#include <array>
#include <vector>
#include <fstream>
#include <cassert>
#include <cmath>
using namespace printsphere;
using namespace printsphere::assets;
struct Strip {
 int X,Y,W,H;
 std::vector<uint16_t> data;
 Strip(int x,int y,int w,int h):X(x),Y(y),W(w),H(h),data(w*h){}
 int x(){return X;}int y(){return Y;}int width(){return W;}int height(){return H;}
 uint16_t *data565(){return data.data();}
};
int main(){
  // Compare partial SPI windows with an independent full, generic render
  // translated by one pixel to deliberately bypass the native fast path.
  {
    std::mt19937 rng(483);
    Strip screen(0,0,240,240);
    std::vector<uint8_t> pixels(152*96*2);
    for(auto &b:pixels)b=rng();
    for(unsigned n=0;n<150;++n){
      printsphere_wire::Changes changed;
      changed.valid=n!=0;
      for(unsigned i=0;i<(n%4==0?6000:n%4==1?1:n%4==2?75:0);++i){
        unsigned pos=rng()%(152*96);
        pixels[pos*2]^=uint8_t(rng());
        changed.mark(pos);
      }
      for(int band=0;band<6;++band){
        auto r=video_window(band,changed);
        if(!r.w)continue;
        assert(r.w*r.h<=240*32 && r.x>=0 && r.y>=27 && r.y+r.h<=213 && r.x+r.w<=240);
        Strip region(r.x,r.y,r.w,r.h);
        assert(draw_media(region,pixels.data(),152,96,120,120,234,234,true));
        for(int row=0;row<r.h;++row)
          std::copy_n(region.data.data()+row*r.w,r.w,screen.data.data()+(r.y+row)*240+r.x);
      }
      Strip ref(1,0,240,240);
      assert(draw_media(ref,pixels.data(),152,96,121,120,234,234,true));
      assert(screen.data==ref.data);
    }
  }
  {
    std::vector<uint8_t> solid(152*96*2,255);
    Strip dst(0,0,240,240);
    assert(draw_media(dst,solid.data(),152,96,120,120,234,234,true));
    for(int y=0;y<240;++y)for(int x=0;x<240;++x){
      assert(dst.data[y*240+x]==dst.data[(239-y)*240+x]);
      assert(dst.data[y*240+x]==dst.data[y*240+239-x]);
    }
    assert(dst.data[55*240+120]==0);
    for(int y:{31,208})for(int x:{48,191})assert(dst.data[y*240+x]==0xffff);
    for(int y:{34,205})for(int x:{68,171})assert(dst.data[y*240+x]==0);
    assert(dst.data[55*240+200]!=0x4200);
    assert(dst.data[188*240+160]==0);
    for(int width:{152,144,128,112,96}){
      const int height=width*96/152;
      std::vector<uint8_t> pixels(width*height*2,127);
      Strip other(0,0,240,240);
      assert(draw_media(other,pixels.data(),width,height,120,120,234,234,true));
      for(int i=0;i<240*240;++i) {
        assert((dst.data[i]==0)==(other.data[i]==0));
        assert((dst.data[i]==0x6719)==(other.data[i]==0x6719));
      }
    }
  }
  {
    // The same Q16 factor must position vertical and horizontal test lines.
    std::vector<uint8_t> grid(152*96*2,0);
    for(int y=0;y<96;++y)for(int x=0;x<152;++x)
      if(x==95||x==96||y==67||y==68)grid[2*(y*152+x)]=grid[2*(y*152+x)+1]=255;
    Strip dst(0,0,240,240);
    assert(draw_media(dst,grid.data(),152,96,120,120,234,234,true));
    for(int k=0;k<50;k++){
      const auto pixel=dst.data[120*240+120+k];
      assert(pixel==dst.data[(120+k)*240+120]);
      assert(pixel==dst.data[95*240+120+k]);
      assert(pixel==dst.data[(120+k)*240+195]);
    }
    int span=0;
    for(int x=1;x<234;x+=2)for(int y=1;y<234;y+=2)
      if(x*x+y*y<=234*234 && camera_inset(x,y)>0)span=std::max(span,y+1);
    assert(CAMERA_HEIGHT==span);
  }
  for(int mode=0;mode<3;++mode){
    bool cam=mode==2;
    int w=cam?152:mode?128:48,h=cam?96:w;
    std::vector<uint8_t> rgb(2*w*h);
    for(int y=0;y<h;y++)for(int x=0;x<w;x++){
      double a=(x+.5)/w,b=(y+.5)/h;if(cam)a=.5+(a-.5)*.92;
      int r=0,g=8,c=16;
      if(cam){
        r=34+int(43*b);g=r+5;c=r+9;
        if(a<.17||a>.83){r=21;g=27;c=32;}
        if(b>.39 && fabs(a-.5)<.26+.32*(b-.39)){
          r=60;g=70;c=74;
          if(y%9==0||x%11==0){r+=20;g+=20;c+=20;}
        }
        if(b<.19){r=28;g=32;c=36;}
        if(b>.15&&b<.32&&fabs(a-.52)<.11){r=210;g=213;c=212;}
        if(b>.31&&b<.42&&fabs(a-.52)<.05){r=38;g=39;c=44;}
      }
      double u=(a-.5)*(cam?1.6:1),v=(b-(cam?.56:.50))*(cam?1.8:1);
      if(cam)u*=1.58;
      double radius=.27+.07*cos(v*12);
      double e=pow(u/radius,2)+pow((fabs(v)-.32)/.098,2);
      if((fabs(v)<.32&&fabs(u)<radius)||e<1){
        double light=.75-.35*sin(u*10)+.04*cos(75*v);
        if(v<-.30&&e<.72)light=.31;
        r=int(24*light);g=int(205*light);c=int(219*light);
      }
      uint16_t pixel=((r&248)<<8)|((g&252)<<3)|(c>>3);
      int i=2*(y*w+x);rgb[i]=pixel;rgb[i+1]=pixel>>8;
    }
    std::vector<uint16_t> baseline;
    for(int rows:{240,32,13}){
      std::vector<uint16_t> result;
      for(int top=0;top<240;top+=rows){
        Strip s(0,top,240,std::min(rows,240-top));
        auto &bg=mode?menu:dial;
        for(int y=top;y<top+s.H;y++){
          auto p=bg.runs+bg.rows[y];int x=0;
          while(x<240){int run=*p++;std::fill_n(s.data565()+(y-top)*240+x,run>>8,bg.palette[run&255]);x+=run>>8;}
        }
        assert(draw_media(s,rgb.data(),w,h,120,cam?120:mode?113:126,cam?234:mode?156:76,cam?234:mode?150:64,cam));
        if(mode&&!cam)media_hud(s);
        result.insert(result.end(),s.data.begin(),s.data.end());
      }
      if(rows==240)baseline=result;else assert(result==baseline);
    }
    {
      int x=80;
      for(auto mask:{icon14_error,icon14_load,icon14_heat,icon14_home,icon14_download}){
        for(int y=0;y<16;y++)for(int i=0;i<16;i++){
          int alpha=mask[y*14/16*14+i*14/16];
          auto &q=baseline[((mode?185:159)+y)*240+x+i];
          uint16_t p=media_mix(__builtin_bswap16(q),x==112?0xfd46:mode?0x536f:0x21e8,alpha*32/15);
          q=__builtin_bswap16(p);
        }x+=16;
      }
    }
    std::ofstream out("previews/round/"+std::to_string(mode)+".rgb",std::ios::binary);
    for(auto pixel:baseline){
      auto p=__builtin_bswap16(pixel);
      out.put((p>>11)*255/31);out.put(((p>>5)&63)*255/63);out.put((p&31)*255/31);
    }
  }
}
