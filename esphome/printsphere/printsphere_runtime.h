#pragma once
#include <array>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <vector>
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/preferences.h"
#include "esphome/components/api/api_server.h"
#include "printsphere_canvas.h"
#include "printsphere_media_draw.h"
#include "printsphere_policy.h"
#include "printsphere_status.h"
#include "printsphere_sources.h"
#include "printsphere_settings.h"
#include "printsphere_info.h"
#include "printsphere_download_bindings.h"
#include "printsphere_focus.h"
#include "printsphere_moonraker.h"
#include "printsphere_assets.h"

namespace printsphere {

inline DirectSources sources;
inline Settings printer_settings = default_settings();
inline InfoCarousel info_carousel;
inline EntityPool binding_names;
inline AutoFocus focus;
inline MoonrakerAdapter moonraker;
inline esphome::ESPPreferenceObject settings_preference;
inline esphome::ESPPreferenceObject ui_migration_preference;
inline esphome::ESPPreferenceObject download_preference;
inline DownloadBindings download_bindings{};
inline DownloadBindings saved_download_bindings{};
inline bool download_bindings_pending{false};

inline bool has_ha_client(esphome::api::APIServer *server) {
  for (const auto &c : server->active_clients())
    if (c->is_authenticated() && !c->is_marked_for_removal() &&
        std::strncmp(c->get_name(), "Home Assistant ", 15) == 0) return true;
  return false;
}

// Each partial repaint starts at the nearest64px RLE checkpoint instead of
// walking every run to its left. These indexes are generated at compile time
// and remain in flash (2 *240 *3 *4 bytes); no framebuffer or heap is added.
// Low16 bits hold a run offset and the next8 bits its starting x coordinate.
using BackdropSeek = std::array<std::array<uint32_t,3>,240>;
static_assert(sizeof(assets::dial_runs)/sizeof(uint16_t)<=65536U &&
              sizeof(assets::menu_runs)/sizeof(uint16_t)<=65536U,
              "Backdrop run offsets must fit the packed flash index");
constexpr BackdropSeek make_backdrop_seek(const assets::Bitmap &bitmap) {
  BackdropSeek seek{};
  for (unsigned y=0;y<240;++y) {
    unsigned run=bitmap.rows[y],x=0;
    for (unsigned slot=0;slot<3;++slot) {
      const unsigned target=(slot+1U)*64U;
      while (x+(bitmap.runs[run]>>8U)<=target) x+=bitmap.runs[run++]>>8U;
      seek[y][slot]=run|(x<<16U);
    }
  }
  return seek;
}
inline constexpr BackdropSeek DIAL_SEEK=make_backdrop_seek(assets::dial);
inline constexpr BackdropSeek MENU_SEEK=make_backdrop_seek(assets::menu);

inline void backdrop(StripCanvas &c, bool home) {
  const auto &b = home ? assets::dial : assets::menu;
  const auto &seek = home ? DIAL_SEEK : MENU_SEEK;
  const int slot=c.x()/64-1;
  for (int y=c.y(); y<c.y()+c.height(); ++y) {
    const uint32_t start=slot<0 ? b.rows[y] : seek[y][slot];
    const uint16_t *p=b.runs+(start&0xffffU);
    int x=start>>16U;
    while (x<c.x()+c.width()) {
      const uint16_t run=*p++;
      const int end=x+(run>>8);
      const int left=std::max(x,c.x()), right=std::min(end,c.x()+c.width());
      if (left<right) std::fill_n(c.data565()+(y-c.y())*c.width()+left-c.x(),
                                 right-left,b.palette[run&255]);
      x=end;
    }
  }
}

// One geometry definition for the core, wake, head light and dirty rectangles.
// v4.5.6: extend ONLY the outer tip: 29 px (r61..90), formerly 23 px (r61..84).
// The central origin is unchanged; the scale artwork gives the tip/light room.
// Doubled radii preserve the half-pixel AA edges without per-pixel float math.
struct NeedleGeometry {
  static constexpr int INNER_RADIUS=61;
  static constexpr int OUTER_RADIUS=90;
  static constexpr int BOX_PADDING=6;
  static constexpr float HALF_WIDTH=1.9f;
  static constexpr int INNER_AA_2=2*INNER_RADIUS-1;
  static constexpr int OUTER_AA_2=2*OUTER_RADIUS+1;
  static constexpr int INNER_SQ=INNER_AA_2*INNER_AA_2;
  static constexpr int OUTER_SQ=OUTER_AA_2*OUTER_AA_2;
  static constexpr int INNER_RAMP=(INNER_AA_2+2)*(INNER_AA_2+2)-INNER_SQ;
  static constexpr int OUTER_RAMP=OUTER_SQ-(OUTER_AA_2-2)*(OUTER_AA_2-2);
  static constexpr int RADIAL_SPAN=OUTER_SQ-INNER_SQ;
  static constexpr int GLOW_INNER_2=2*INNER_RADIUS-3;
  static constexpr int GLOW_OUTER_2=2*OUTER_RADIUS+3;
  static constexpr int GLOW_HALF_WIDTH_2=9;
  static constexpr int GLOW_END_RAMP_2=3;
};

struct Rect { int x,y,w,h; };
struct NeedlePose { float value,nx,ny; Rect box; };
// The scheduler and all three effect layers use the same small set of poses.
// Cache four exact float inputs, without quantizing the angle or changing AA.
// Drawing is synchronous on the main loop; workers never access this cache.
// Zero initialization needs114 bytes plus alignment, without heap allocation.
inline std::array<NeedlePose,4> needle_poses{};
inline uint8_t needle_pose_count{0},needle_pose_next{0};
inline const NeedlePose &needle_pose(float value) {
  value=std::clamp(value,0.0f,100.0f);
  for (unsigned i=0;i<needle_pose_count;++i)
    if (needle_poses[i].value==value) return needle_poses[i];
  auto &pose=needle_poses[needle_pose_next];
  needle_pose_next=(needle_pose_next+1U)%needle_poses.size();
  needle_pose_count=std::min<unsigned>(needle_pose_count+1U,needle_poses.size());
  const float t=(-130.0f+2.6f*value)*0.0174532925199433f;
  pose.value=value;pose.nx=std::sin(t);pose.ny=-std::cos(t);
  const float x0=119.5f+NeedleGeometry::INNER_RADIUS*pose.nx, x1=119.5f+NeedleGeometry::OUTER_RADIUS*pose.nx;
  const float y0=119.5f+NeedleGeometry::INNER_RADIUS*pose.ny, y1=119.5f+NeedleGeometry::OUTER_RADIUS*pose.ny;
  const int x=int(std::floor(std::min(x0,x1)-NeedleGeometry::BOX_PADDING));
  const int y=int(std::floor(std::min(y0,y1)-NeedleGeometry::BOX_PADDING));
  pose.box={x,y,int(std::ceil(std::max(x0,x1)+NeedleGeometry::BOX_PADDING))-x+1,
                int(std::ceil(std::max(y0,y1)+NeedleGeometry::BOX_PADDING))-y+1};
  return pose;
}
inline Rect needle_box(float value) { return needle_pose(value).box; }
struct NeedleRegions { std::array<Rect,2> rects; unsigned count; };
inline Rect rectangle_union(Rect a,Rect b) {
  const int x=std::min(a.x,b.x),y=std::min(a.y,b.y);
  return {x,y,std::max(a.x+a.w,b.x+b.w)-x,std::max(a.y+a.h,b.y+b.h)-y};
}
// The sweep glow is bounded to fourteen percent of the 260-degree dial. Its
// trailing edge is a visual effect, not a sensor value or a queued frame.
inline float needle_tail(float head,float delayed) {
  return std::clamp(delayed,std::max(0.0f,head-14.0f),std::min(100.0f,head+14.0f));
}
inline Rect needle_frame_box(float head,float tail) {
  head=std::clamp(head,0.0f,100.0f);tail=needle_tail(head,tail);
  Rect box=rectangle_union(needle_box(head),needle_box(tail));
  // Arc extrema can be outside its endpoint boxes near the cardinal axes.
  const float first=std::min(head,tail),last=std::max(head,tail);
  for(float p:{40.0f/2.6f,50.0f,220.0f/2.6f})
    if(p>first&&p<last)box=rectangle_union(box,needle_box(p));
  return box;
}
inline NeedleRegions needle_frame_regions(float old_head,float old_tail,float head,float tail) {
  const Rect old_box=needle_frame_box(old_head,old_tail),new_box=needle_frame_box(head,tail);
  const Rect united=rectangle_union(old_box,new_box);
  if(std::size_t(united.w)*united.h<=StripCanvas::MAX_PIXELS)
    return {{{united,{0,0,0,0}}},1};
  // Both complete frame footprints fit the tile individually; commit both
  // before returning to the main loop, including after exceptional jumps.
  return {{{old_box,new_box}},2};
}
inline NeedleRegions needle_regions(float old_value,float new_value) {
  const Rect a=needle_box(old_value),b=needle_box(new_value);
  const int x=std::min(a.x,b.x),y=std::min(a.y,b.y);
  const Rect united{x,y,std::max(a.x+a.w,b.x+b.w)-x,
                         std::max(a.y+a.h,b.y+b.h)-y};
  if(std::size_t(united.w)*united.h<=StripCanvas::MAX_PIXELS)
    return {{{united,{0,0,0,0}}},1};
  // Exceptional jumps (e.g. a long network stall) can exceed the tile buffer.
  // Both small regions still have to be committed in the SAME service call.
  return {{{a,b}},2};
}
// Exact floor(v/255) on 0..65025 (all bounded blend/opacity products below).
// Avoid the C3 -Os integer divide without discarding any coverage levels.
inline unsigned div255(unsigned v) { return (v+1U+(v>>8U))>>8U; }
inline void blend565(uint16_t &packed, esphome::Color color, unsigned alpha) {
  const unsigned old=__builtin_bswap16(packed);
  const unsigned r=div255(((old>>11)&31)*(255-alpha)+(color.r>>3)*alpha+127);
  const unsigned g=div255(((old>>5)&63)*(255-alpha)+(color.g>>2)*alpha+127);
  const unsigned b=div255((old&31)*(255-alpha)+(color.b>>3)*alpha+127);
  packed=__builtin_bswap16(uint16_t((r<<11)|(g<<5)|b));
}
inline void needle_trail(StripCanvas &c,float head,float delayed,esphome::Color color,unsigned strength=255) {
  if(!strength)return;
  head=std::clamp(head,0.0f,100.0f);
  const float tail=needle_tail(head,delayed);
  if(std::abs(head-tail)<0.08f)return;
  const Rect box=needle_frame_box(head,tail);
  if(!c.intersects(box.x,box.y,box.w,box.h))return;
  constexpr int32_t Q=16384;
  const auto &head_pose=needle_pose(head);
  const int32_t hx=static_cast<int32_t>(head_pose.nx*Q),hy=static_cast<int32_t>(head_pose.ny*Q);
  const auto &tail_pose=needle_pose(tail);
  const int32_t tx=static_cast<int32_t>(tail_pose.nx*Q),ty=static_cast<int32_t>(tail_pose.ny*Q);
  const int32_t direction=head>tail?1:-1;
  const int x0=std::max(c.x(),box.x),x1=std::min(c.x()+c.width(),box.x+box.w);
  const int y0=std::max(c.y(),box.y),y1=std::min(c.y()+c.height(),box.y+box.h);
  // Half-pixel sample coordinates and Q14 edge distances keep the pixel loop
  // integer-only on the C3. No per-pixel sqrt, atan2 or floating-point divide.
  const int32_t first_vx=2*x0-239;
  const int32_t step_from=-2*direction*ty,step_to=2*direction*hy;
  for(int y=y0;y<y1;++y){
    const int32_t vy=2*y-239;
    int32_t r2=first_vx*first_vx+vy*vy,step_r2=4*first_vx+4;
    int32_t from_tail=direction*(tx*vy-ty*first_vx);
    int32_t to_head=direction*(first_vx*hy-vy*hx);
    uint16_t *dest=c.data565()+(y-c.y())*c.width()+x0-c.x();
    for(int x=x0;x<x1;++x,++dest,r2+=step_r2,step_r2+=8,
        from_tail+=step_from,to_head+=step_to){
    if(r2<=NeedleGeometry::INNER_SQ||r2>=NeedleGeometry::OUTER_SQ)continue;
    if(from_tail<=-Q||to_head<=-Q)continue;
    const int32_t span=from_tail+to_head;
    if(span<=0)continue;
    const int32_t along=std::clamp<int32_t>(from_tail*255/span,0,255);
    const int32_t edge=std::clamp<int32_t>((std::min(from_tail,to_head)+Q)*255/(2*Q),0,255);
    const int32_t radial_edge=std::clamp<int32_t>(std::min(
        (r2-NeedleGeometry::INNER_SQ)*255/NeedleGeometry::INNER_RAMP,
        (NeedleGeometry::OUTER_SQ-r2)*255/NeedleGeometry::OUTER_RAMP),0,255);
    const int32_t radial=100+(r2-NeedleGeometry::INNER_SQ)*155/NeedleGeometry::RADIAL_SPAN;
    unsigned opacity=static_cast<unsigned>(220*(along*along+along*255)/(2*255*255));
    opacity=div255(opacity*static_cast<unsigned>(radial));
    opacity=div255(opacity*static_cast<unsigned>(std::min(edge,radial_edge)));
    opacity=div255(opacity*std::min(strength,255U));
    if(opacity)blend565(*dest,color,opacity);
    }
  }
}
inline void needle_glow(StripCanvas &c,float value,unsigned strength,esphome::Color color) {
  if(!strength)return;
  const auto &pose=needle_pose(value);
  const auto box=pose.box;
  if(!c.intersects(box.x,box.y,box.w,box.h))return;
  constexpr int32_t Q=16384;
  const int32_t nx=static_cast<int32_t>(pose.nx*Q),ny=static_cast<int32_t>(pose.ny*Q);
  const int x0=std::max(c.x(),box.x),x1=std::min(c.x()+c.width(),box.x+box.w);
  const int y0=std::max(c.y(),box.y),y1=std::min(c.y()+c.height(),box.y+box.h);
  const int32_t first_vx=2*x0-239;
  for(int y=y0;y<y1;++y){
    const int32_t vy=2*y-239;
    int32_t along=first_vx*nx+vy*ny,cross=first_vx*ny-vy*nx;
    uint16_t *dest=c.data565()+(y-c.y())*c.width()+x0-c.x();
    for(int x=x0;x<x1;++x,++dest,along+=2*nx,cross+=2*ny){
    const int32_t across=std::abs(cross);
    if(across>=NeedleGeometry::GLOW_HALF_WIDTH_2*Q||
       along<=NeedleGeometry::GLOW_INNER_2*Q||along>=NeedleGeometry::GLOW_OUTER_2*Q)continue;
    const int32_t lateral=(NeedleGeometry::GLOW_HALF_WIDTH_2*Q-across)*255/(NeedleGeometry::GLOW_HALF_WIDTH_2*Q);
    const int32_t ends=std::clamp<int32_t>(std::min(
        along-NeedleGeometry::GLOW_INNER_2*Q,NeedleGeometry::GLOW_OUTER_2*Q-along)*255/
        (NeedleGeometry::GLOW_END_RAMP_2*Q),0,255);
    unsigned opacity=static_cast<unsigned>(190*lateral*lateral/(255*255));
    opacity=div255(div255(opacity*static_cast<unsigned>(ends))*std::min(strength,255U));
    if(opacity)blend565(*dest,color,opacity);
    }
  }
}
// Simple pointed needle: 3.6 px heel, 3.0 px shoulder at r80, point at r90.
// The 1 px antialias ramp is included in the affine side planes. The pointer
// keeps the r61..90 body, existing 6 px ROI padding, head glow and trail.
inline void needle(StripCanvas &c,float value,esphome::Color color) {
  const auto &pose=needle_pose(value);
  const auto box=pose.box;
  if (!c.intersects(box.x,box.y,box.w,box.h)) return;
  constexpr int32_t Q=1<<21;
  constexpr float BODY_SLOPE=0.3f/19.0f;
  constexpr float TIP_SLOPE=0.15f;
  constexpr int32_t BODY_Q=static_cast<int32_t>((2.3f+61.0f*BODY_SLOPE)*(2*Q)+0.5f);
  constexpr int32_t TIP_Q=28*Q;
  const int32_t nx=static_cast<int32_t>(std::lround(pose.nx*Q));
  const int32_t ny=static_cast<int32_t>(std::lround(pose.ny*Q));
  // Precompute the two tapered side planes once per pose. Scanline and pixel
  // steps below only add/subtract integers: no per-pixel float or division.
  const int32_t bx=static_cast<int32_t>(std::lround(nx*BODY_SLOPE));
  const int32_t by=static_cast<int32_t>(std::lround(ny*BODY_SLOPE));
  const int32_t tx=static_cast<int32_t>(std::lround(nx*TIP_SLOPE));
  const int32_t ty=static_cast<int32_t>(std::lround(ny*TIP_SLOPE));
  const int x0=std::max(c.x(),box.x),x1=std::min(c.x()+c.width(),box.x+box.w);
  const int y0=std::max(c.y(),box.y),y1=std::min(c.y()+c.height(),box.y+box.h);
  const int32_t vx=2*x0-239,dx_along=2*nx,dx_cross=2*ny;
  for(int y=y0;y<y1;++y){
    const int32_t vy=2*y-239;
    int32_t along=vx*nx+vy*ny,cross=vx*ny-vy*nx;
    int32_t body=BODY_Q-vx*bx-vy*by,tip=TIP_Q-vx*tx-vy*ty;
    uint16_t *dest=c.data565()+(y-c.y())*c.width()+x0-c.x();
    for(int x=x0;x<x1;++x,++dest,along+=dx_along,cross+=dx_cross,body-=2*bx,tip-=2*tx){
      const int32_t coverage=std::min(std::min(body,tip)-std::abs(cross),std::min(
          along-NeedleGeometry::INNER_AA_2*Q,NeedleGeometry::OUTER_AA_2*Q-along));
      if(coverage<=0)continue;
      const unsigned alpha=static_cast<unsigned>((std::min(coverage,2*Q)*255+Q)/(2*Q));
      if(alpha)blend565(*dest,color,alpha);
    }
  }
}

inline constexpr int LAMP_SIZE=16;
inline constexpr Rect LAMP_BOUNDS{80,159,80,16};
inline void icon(StripCanvas &c,int cx,int cy,const uint8_t *mask,esphome::Color color) {
  const int left=cx-LAMP_SIZE/2,top=cy-LAMP_SIZE/2;
  if (!c.intersects(left,top,LAMP_SIZE,LAMP_SIZE)) return;
  const int x0=std::max(c.x(),left),x1=std::min(c.x()+c.width(),left+LAMP_SIZE);
  const int y0=std::max(c.y(),top),y1=std::min(c.y()+c.height(),top+LAMP_SIZE);
  for(int y=y0;y<y1;++y)for(int x=x0;x<x1;++x){
    // Reuse the antialiased14px masks at16px. Integer sampling has no extra
    // asset buffer, allocation or floating-point work in a lamp repaint.
    unsigned a=mask[((y-top)*14/LAMP_SIZE)*14+(x-left)*14/LAMP_SIZE]*17;
    if(a)blend565(c.data565()[(y-c.y())*c.width()+x-c.x()],color,a);
  }
}

struct Snapshot {
  DownloadView download{};
  int page{0}; bool linked{false},ready{false},blink_on{true};
  float needle_value{0},needle_tail_value{0};
  uint8_t needle_glow_alpha{0};
  bool holding_live_data{false};
  Policy::Ceremony ceremony{Policy::Ceremony::NONE};
  status::Flags flags{};
  std::vector<std::string> status,ams1,ams2,ams3,ams4,external,errors;
  std::string notice,media_profile;
  std::string printer_name;
  std::array<std::string,10> printer_names{{"H2C","A1-1","A1-2"}};
  std::array<std::string,10> printer_states{{"WAITING","WAITING","WAITING"}};
  bool dual_nozzle{true};
  uint8_t info_item{0},center_mask{15};
  std::array<VideoWindow,6> windows{};
  uint32_t image_generation{0};bool image_ready{false},image_loading{false};
  bool center_auto{true},direct_lan{false};int center_seconds{5},page_seconds{12},display_settings_tab{0},selected_profile{0};
  int picker_offset{0};
  int ams_index{0}; bool auto_dim{false},auto_pages{false},auto_off{false};
  uint32_t confirm_stop{0};
};

inline void lamps(StripCanvas &c,const Snapshot &s,int lamp_y=167,bool hud=false) {
  using namespace status;
  using namespace assets;
  const esphome::Color dim(hud?86:37,hud?109:57,hud?124:68),amber(255,171,49),red(255,67,67),blue(85,184,255),violet(174,118,255);
  const bool test=s.ceremony!=Policy::Ceremony::NONE;
  const auto &f=s.flags;
  const uint8_t *e=f.error?icon14_error:(f.error_unknown||!s.ready?icon14_unknown:icon14_error);
  esphome::Color ec=f.error?red:(f.error_unknown&&s.ready?amber:dim);
  icon(c,88,lamp_y,test?icon14_error:e,test?red:ec);
  const uint8_t *m=icon14_load;
  if(f.material==Material::UNLOAD)m=icon14_unload;
  else if(f.material==Material::CHANGE)m=icon14_change;
  const bool ml=f.material!=Material::NONE&&(!f.blink_material||s.blink_on);
  icon(c,104,lamp_y,test?icon14_load:m,test||ml?amber:dim);
  const uint8_t *th=f.thermal==Thermal::COOL?icon14_cool:icon14_heat;
  const bool tl=f.thermal!=Thermal::NONE&&(!f.blink_thermal||s.blink_on);
  icon(c,120,lamp_y,test?icon14_heat:th,test?amber:tl?(f.thermal==Thermal::COOL?blue:amber):dim);
  const uint8_t *mo=icon14_home;
  esphome::Color mc=amber;
  switch(f.motion){
    case Motion::HOME: mo=icon14_home;break;
    case Motion::LEVEL:mo=icon14_level;mc=violet;break;
    case Motion::CALIBRATE:mo=icon14_calibrate;mc=violet;break;
    case Motion::CLEAN:mo=icon14_clean;break;
    case Motion::INSPECT:mo=icon14_inspect;mc=blue;break;
    case Motion::PAUSE:mo=icon14_pause;break;
    case Motion::CUT:mo=icon14_cut;break;
    default:break;
  }
  const bool ol=f.motion!=Motion::NONE&&(!f.blink_motion||s.blink_on);
  icon(c,136,lamp_y,test?icon14_home:mo,test?amber:ol?mc:dim);
  // Separate lamp: homing/heat/HMS remain visible during file preparation.
  const bool dl=s.ready&&s.download.preparing&&s.blink_on;
  icon(c,152,lamp_y,icon14_download,test||dl?blue:dim);
}

// A moving needle first grows its wake from the actual departure point. Once
// the speed-dependent length is filled, the edge follows, but never retreats
// over already-vacated positions during a decelerate/reaccelerate retarget.
// Eight bytes of state replace any path history. advance() consumes samples in
// chronological order; repeating a sample is idempotent. The curve itself is
// still a pure time function. Both live printing and ceremonies use this path.
class NeedleTrail {
 public:
  static constexpr float GAIN_MS=1800.0f;
  static constexpr float MAX_PERCENT=14.0f;
  static constexpr float FULL_GLOW_PERCENT=0.6f;
  struct Visual { float head,tail;uint8_t glow;bool active; };
  void reset(float head=0) { tail_=std::clamp(head,0.0f,100.0f);direction_=0; }
  void begin(float origin,int direction) {
    const int8_t next=direction<0?-1:1;
    if(next!=direction_)tail_=std::clamp(origin,0.0f,100.0f);
    direction_=next;
  }
  Visual advance(float head,float velocity,bool active) {
    head=std::clamp(head,0.0f,100.0f);
    if(!active){reset(head);return {head,head,0,false};}
    if(!direction_)begin(head,velocity<0?-1:1);
    const float speed=std::abs(velocity)*GAIN_MS;
    const float extent=MAX_PERCENT*speed/(MAX_PERCENT+speed);
    const float wanted=needle_tail(head,head-direction_*extent);
    // The old edge is also the growth anchor. Same-direction target updates
    // retain it, so a new sensor value cannot cut or rewind an existing wake.
    tail_=direction_>0?std::clamp(std::max(tail_,wanted),std::max(0.0f,head-MAX_PERCENT),head):
                       std::clamp(std::min(tail_,wanted),head,std::min(100.0f,head+MAX_PERCENT));
    const float light=Policy::smoother(std::abs(head-tail_)/FULL_GLOW_PERCENT);
    return {head,tail_,static_cast<uint8_t>(255*light+0.5f),true};
  }
 private:
  float tail_{0};
  int8_t direction_{0};
};

// Finite-duration, monotone quintic Bezier interpolation of received progress.
// A resting start uses the ceremony's smootherstep curve: both velocity and
// acceleration approach zero at the destination. Compatible retargets carry
// their current velocity AND acceleration, with no queued stale destinations.
// Test the actual derivative polynomial, not just ordered Bezier controls:
// the latter would shorten normal late retargets to a visible 14ms jump.
// A reversal cannot preserve forward momentum and remain monotone; exceptional
// incompatible derivatives are projected while the nominal duration is kept.
class ProgressNeedle {
 public:
  static constexpr uint32_t DEFAULT_SMOOTHING_MS=1500U;
  static constexpr float TRAIL_GAIN_MS=NeedleTrail::GAIN_MS;
  static constexpr float TRAIL_MAX_PERCENT=NeedleTrail::MAX_PERCENT;
  static constexpr float TRAIL_FULL_GLOW_PERCENT=NeedleTrail::FULL_GLOW_PERCENT;
  using Visual=NeedleTrail::Visual;
  void reset() { valid_=false;trail_.reset(); }
  bool valid() const { return valid_; }
  void settle() { if(valid_){from_=target_;control1_=control2_=0;duration_=0;trail_.reset(target_);} }
  float target() const { return target_; }
  bool moving(uint32_t now) const {
    return valid_ && duration_!=0 && uint32_t(now-started_)<duration_;
  }
  float value(uint32_t now) const { return sample_(now).value; }
  float velocity(uint32_t now) const { return sample_(now).velocity; }
  float acceleration(uint32_t now) const { return sample_(now).acceleration; }
  Visual visual(uint32_t now) {
    const auto sample=sample_(now);
    const uint32_t elapsed=now-started_;
    return trail_.advance(sample.value,sample.velocity,valid_&&duration_&&elapsed<duration_);
  }
  bool retarget(float target,uint32_t now,uint32_t duration_ms) {
    if(!std::isfinite(target)||target<0.0f||target>100.0f){reset();return false;}
    if(!valid_){from_=target_=target;control1_=control2_=0;started_=now;duration_=0;valid_=true;trail_.reset(target);return true;}
    if(target==target_){if(!visual(now).active)settle();return false;}
    const auto current=sample_(now);
    // First consume the old curve at this instant. A compatible retarget keeps
    // its edge; a reversal starts a new wake at the current head instead.
    trail_.advance(current.value,current.velocity,moving(now));
    from_=current.value;target_=target;started_=now;
    duration_=std::clamp<uint32_t>(duration_ms,100U,2000U);
    const float delta=target_-from_;
    if(std::abs(delta)<0.00001f){from_=target_;control1_=control2_=0;duration_=0;trail_.reset(target_);return true;}
    trail_.begin(from_,delta<0?-1:1);
    control1_=control2_=0;
    const float direction=delta>0?1.0f:-1.0f,distance=std::abs(delta);
    // P0=from, P1=from+v*T/5, P2=from+2*v*T/5+a*T*T/20,
    // P3=P4=P5=target. Its derivative is 5*(1-u)^2*Q(u)/T with
    // Q=c1*(1-u)^2+4*(c2-c1)*(1-u)*u+6*(delta-c2)*u^2.
    // Q is only quadratic: check its endpoints and interior minimum exactly.
    // Negative acceleration can put P2 behind P1 while Q stays nonnegative.
    // Keeping these valid curves retains C2 and the complete nominal duration.
    if(current.velocity*direction>=0){
      const float time=static_cast<float>(duration_);
      float c1=current.velocity*time/5.0f;
      float c2=2.0f*c1+current.acceleration*time*time/20.0f;
      if(std::isfinite(c1)&&std::isfinite(c2)){
        if(!monotone_(c1*direction,c2*direction,distance)){
          // Very close/incompatible targets cannot retain every derivative
          // while staying bounded. Preserve position and compatible velocity
          // where possible, project only the necessary control(s), and never
          // turn a full-length animation into a one-frame segment.
          c1=direction*std::clamp(c1*direction,0.0f,distance);
          c2=direction*std::clamp(c2*direction,c1*direction,distance);
        }
        control1_=c1;control2_=c2;
      }
    }
    return true;
  }
 private:
  static bool monotone_(float c1,float c2,float distance){
    if(c1<0.0f||c2>distance)return false;
    const float a=5.0f*c1-10.0f*c2+6.0f*distance;
    const float b=4.0f*c2-6.0f*c1;
    return !(a>0.0f&&b<0.0f&&b>-2.0f*a)||4.0f*a*c1>=b*b;
  }
  struct Sample { float value,velocity,acceleration; };
  Sample sample_(uint32_t now) const {
    if(!valid_)return {0,0,0};
    const uint32_t elapsed=now-started_;
    if(duration_==0||elapsed>=duration_)return {target_,0,0};
    const float u=static_cast<float>(elapsed)/static_cast<float>(duration_);
    const float w=1.0f-u,u2=u*u,u3=u2*u,w2=w*w,w3=w2*w,delta=target_-from_;
    const float time=static_cast<float>(duration_);
    // Evaluate from the nearer endpoint in Bernstein form. In particular,
    // target minus the remaining distance avoids cancelling a large from_
    // against a nearly equal delta when settling near zero.
    const float value=u<=0.5f?
        from_+5.0f*w3*w*u*control1_+10.0f*w3*u2*control2_+
          (10.0f*w2*u3+5.0f*w*u3*u+u3*u2)*delta:
        target_-w3*(w2*delta+5.0f*w*u*(delta-control1_)+10.0f*u2*(delta-control2_));
    const float velocity=5.0f*(w3*w*control1_+4.0f*w3*u*(control2_-control1_)+
                              6.0f*w2*u2*(delta-control2_))/time;
    const float acceleration=20.0f*(w3*(control2_-2.0f*control1_)+
        3.0f*w2*u*(delta-2.0f*control2_+control1_)+3.0f*w*u2*(control2_-delta))/(time*time);
    return {std::clamp(value,std::min(from_,target_),std::max(from_,target_)),velocity,acceleration};
  }
  bool valid_{false};
  NeedleTrail trail_;
  float from_{0},target_{0},control1_{0},control2_{0};
  uint32_t started_{0},duration_{0};
};

// Match the production draw's ready/online/progress/job gates. Temperature-only
// readiness must not invent a progress needle or expose data during ceremony.
inline float live_progress_target(const Snapshot &s) {
  if(!s.ready||s.status.size()!=19)return NAN;
  if(s.download.preparing)return s.download.target();
  std::string ps=s.status[1];
  for(auto &c:ps)c=static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if(ps=="unknown"||ps=="unavailable"||ps=="offline"||ps=="not_configured"||ps=="-")return NAN;
  const bool job=ps=="running"||ps=="printing"||ps=="pause"||ps=="paused"||
                 ps=="finish"||ps=="finished"||s.flags.error;
  if(!job)return NAN;
  char *end=nullptr;
  const char *raw=s.status[3].c_str();
  const float value=std::strtof(raw,&end);
  if(end==raw||*end!='\0'||!std::isfinite(value)||value<0||value>100)return NAN;
  return value;
}

// Runtime owns all temporary pixels. Full scenes use a bounded burst of at
// most two 16/32-row bands; an animation frame is committed as one union ROI
// (or two small ROIs back-to-back), never split across event-loop iterations.
class Runtime {
 public:
  Policy policy;
  RotaryNavigation rotary;
  Snapshot view;
  bool ota{false};
  std::function<void(StripCanvas&)> draw;
  uint32_t last_work_us{0},worst_work_us{0},last_scene_ms{0};
  uint32_t last_service_us{0},worst_service_us{0},last_animation_us{0};
  uint32_t last_live_animation_us{0},needle_smoothing_ms{ProgressNeedle::DEFAULT_SMOOTHING_MS};
  uint32_t last_effect_render_us{0},last_effect_transfer_us{0},last_effect_pixels{0};
  uint32_t render_us{0},spi_us{0},spi_pixels{0};
  uint32_t completed_scenes{0},superseded_pages{0};
  int shown_page{-1};
  unsigned target_fps{60};
  uint32_t data_gap_ms{200},nav_gap_ms{16},render_budget_us{8000};
  float animation_fps() const{return clock_.fps();}
  float live_animation_fps()const{return live_clock_.fps();}
  uint32_t skipped_frames()const{return clock_.skipped();}
  float animation_target_fps()const{return 1000000.0f/clock_.period();}
  unsigned strip_rows()const{return strip_rows_;}
  bool busy()const{return full_;}
  bool media_allowed(int requested_page=-1,bool background_native=false)const{
    if(ota||policy.active()||policy.pending()||busy()||force_||shown_page<0||
       (requested_page>=0&&shown_page!=requested_page))return false;
    // Native RGB565 downloads use their bounded worker and publish only a
    // complete image. Admit them after a committed center scene even when
    // frequent progress targets keep its needle moving continuously. Legacy
    // decoder startup remains behind the strictly-idle compatibility gate.
    if(requested_page==8)return true; // No home needle on the camera page.
    if(background_native&&requested_page==0)
      return !policy.hold_live_data()&&!policy.handoff_pending();
    return !live_clock_active_&&!progress_.moving(esphome::millis())&&(!progress_.valid()||
        (previous_needle_==progress_.target()&&previous_tail_==progress_.target()&&previous_glow_==0));
  }
  void force_refresh(){force_=true;full_=false;shown_page=-1;fast_loop_.stop();}
  void reset_live_needle(){
    reset_progress_();handoff_priming_=false;policy.discard_handoff();
  }

  // The 80-entry semantic lookup runs only when inputs change. The cooperative loop
  // compares existing strings and never constructs a temporary packet/string.
  const status::Flags &classify_live(const std::vector<std::string> &v,
                                   const std::vector<std::string> &filament,
                                   bool ready,uint8_t operation_context=0) {
    static const std::string unknown("unknown"),question("?"),empty;
    const bool valid=v.size()==19;
    const auto &ps=valid?v[1]:unknown;
    const auto &stage=valid?v[2]:unknown;
    const auto &error=valid?v[13]:question;
    const auto &step=valid&&filament.size()==2&&filament[0]==v[0]?filament[1]:empty;
    if(!cache_valid_||ready!=cache_ready_||ps!=cache_ps_||stage!=cache_stage_||
       error!=cache_error_||step!=cache_step_||operation_context!=cache_operation_context_){
      live_flags_=status::classify_with_filament(ps,stage,error,ready,step,operation_context);
      cache_ps_=ps;cache_stage_=stage;cache_error_=error;cache_step_=step;
      cache_ready_=ready;cache_operation_context_=operation_context;cache_valid_=true;
    }
    return live_flags_;
  }

  template<typename Display,typename Capture>
  void service(Display &display,int page,bool &dirty,bool touch,bool visible,
               bool urgent,Capture capture) {
    if(!draw||ota||!visible){full_=false;dirty=true;shown_page=-1;reset_live_needle();ceremony_trail_.reset();fast_loop_.stop();return;}
    const uint32_t now=esphome::millis();
    const uint32_t service_started=esphome::micros();
    if(touch||page!=0)policy.discard_handoff();
    if(handoff_priming_&&!policy.handoff_pending()){
      // An explicit cancellation during the first live repaint must reveal
      // current data normally, not leave its unstarted origin needle behind.
      handoff_priming_=false;reset_progress_();force_refresh();
    }
    if(urgent) force_refresh();
    if(policy.consume_redraw()) force_refresh();
    // Finish the current short scene before selecting the newest requested
    // page. Do NOT repeatedly restart at row zero during a fast rotary gesture.
    // There is no page queue: all superseded intermediate selections disappear.
    if(!full_&&!policy.running()&&(dirty||force_||page!=shown_page)){
      // A changed target during the first live repaint must be captured before
      // its curve starts; the ordinary 200ms telemetry gap cannot delay it.
      const uint32_t gap=(handoff_priming_||page==8)?0U:page!=shown_page?nav_gap_ms:data_gap_ms;
      if(force_||uint32_t(now-last_full_start_)>=gap){
        bool text_patch=page==0&&shown_page==0&&!force_&&
                        view.ceremony==Policy::Ceremony::NONE&&policy.kind()==Policy::Ceremony::NONE;
        const bool old_ready=view.ready,old_error=view.flags.error;
        const bool old_progress_valid=progress_.valid();
        const auto old_download=view.download;
        const auto old_info=view.info_item;const auto old_image_generation=view.image_generation;
        const bool old_image_ready=view.image_ready,old_image_loading=view.image_loading;
        const std::string old_profile=view.media_profile;
        const std::string old_status=view.status.size()==19?view.status[1]:std::string();
        const std::string old_progress=view.status.size()==19?view.status[3]:std::string();
        const std::string old_name=view.printer_name;
        const auto old_flags=view.flags;
        const auto temp=[&](int i){return page==8&&view.status.size()==19?view.status[i]:std::string();};
        const auto old_nozzle=temp(5),old_bed=temp(8);
        const bool old_linked=view.linked,old_holding=view.holding_live_data,old_blink=view.blink_on;
        capture(view);
        view.page=page;view.ceremony=policy.kind();view.blink_on=((now/500U)&1U)==0;
        text_patch=text_patch&&old_ready==view.ready&&old_error==view.flags.error&&
                   old_profile==view.media_profile&&view.status.size()==19&&old_status==view.status[1]&&
                   old_download.preparing==view.download.preparing&&old_download.session==view.download.session;
        if(view.ceremony!=Policy::Ceremony::NONE||page!=0){
          reset_live_needle();view.needle_value=0;view.needle_tail_value=0;view.needle_glow_alpha=0;
        }else{
          const bool was_moving=progress_.moving(now);
          const float target=live_progress_target(view);
          const std::string job=view.status.size()==19?view.status[12]:std::string();
          const bool known_job=!job.empty()&&job!="-"&&job!="unknown"&&job!="None";
          if(view.media_profile!=progress_profile_||view.download.preparing!=progress_download_mode_||
             view.download.session!=progress_download_session_){
            reset_progress_();progress_job_.clear();text_patch=false;
          }else if(known_job&&!progress_job_.empty()&&job!=progress_job_){
            reset_progress_();text_patch=false;
          }
          progress_profile_=view.media_profile;
          progress_download_mode_=view.download.preparing;progress_download_session_=view.download.session;
          if(known_job)progress_job_=job;
          if(policy.handoff_pending()&&std::isfinite(target)){
            // The first live scene keeps the last actually committed sweep
            // angle. Usually this is zero; a delayed loop may have missed the
            // final return frame. Do not flash the target or spend animation
            // time while the full scene is still being transferred.
            if(!handoff_priming_)handoff_origin_=previous_needle_;
            handoff_priming_=true;reset_progress_();
            progress_.retarget(handoff_origin_,now,needle_smoothing_ms);
          }else{
            // An idle/invalid first ready snapshot is not a later startup
            // animation request for an unrelated print. Hidden data may wait
            // for the pending HA ceremony, whose start replaces this intent.
            handoff_priming_=false;
            if(view.ready)policy.discard_handoff();
            if(progress_.retarget(target,now,needle_smoothing_ms)&&!was_moving)live_clock_active_=false;
          }
          const auto visual=progress_.visual(now);
          view.needle_value=visual.head;view.needle_tail_value=visual.tail;view.needle_glow_alpha=visual.glow;
          text_patch=text_patch&&old_progress_valid==progress_.valid();
          // Ordinary telemetry redraws only the text wells. Retain the actual
          // LCD angle until those patches finish; animation then advances it.
          if(text_patch){
            view.needle_value=previous_needle_;view.needle_tail_value=previous_tail_;
            view.needle_glow_alpha=previous_glow_;
          }
        }
        home_text_patch_=text_patch;
        // Temperature/time-only telemetry does not touch the center value or
        // lamps. One lower well replaces three writes, leaving frame deadlines
        // and touch processing more room while the needle stays coherent.
        // Crossing the 500 ms clock phase is irrelevant when no lamp blinks.
        // Otherwise temperature-only updates needlessly froze animation for
        // all three text wells instead of the one lower telemetry well.
        const bool blink_sensitive=view.download.preparing||view.flags.blink_motion||
          view.flags.blink_material||view.flags.blink_thermal;
        home_bottom_only_=text_patch&&old_info==view.info_item&&view.info_item==0&&
          old_image_generation==view.image_generation&&old_image_ready==view.image_ready&&old_image_loading==view.image_loading&&old_download==view.download&&old_progress==view.status[3]&&old_name==view.printer_name&&
          old_linked==view.linked&&old_holding==view.holding_live_data&&(!blink_sensitive||old_blink==view.blink_on)&&
          same_flags_(old_flags,view.flags);
        // A camera frame belongs exclusively to the selected profile.
        // Do not flash a loading placeholder over a committed live frame.
        camera_patch_=page==8&&shown_page==8&&!force_&&view.linked&&old_linked&&
          old_profile==view.media_profile&&((view.image_loading&&(old_image_ready||old_image_loading))||
          (view.image_ready&&old_image_ready&&old_image_generation==view.image_generation));
        // The fixed camera aperture occupies exactly rows 27..212.
        // Retain the caps only when all visible HUD values are unchanged.
        camera_only_=page==8&&shown_page==8&&!camera_patch_&&!force_&&
          view.linked&&old_linked&&old_profile==view.media_profile&&view.image_ready&&
          old_image_ready&&old_name==view.printer_name&&old_ready==view.ready&&
          view.status.size()==19&&old_status==view.status[1]&&old_progress==view.status[3]&&
          old_nozzle==temp(5)&&old_bed==temp(8)&&old_download==view.download&&
          same_flags_(old_flags,view.flags)&&(!blink_sensitive||old_blink==view.blink_on);
        render_us=spi_us=spi_pixels=0;
        band_index_=0;frame_rows_=page==8?32U:strip_rows_;full_=true;
        full_started_=last_full_start_=now;scene_max_us_=0;
        dirty=false;force_=false;shown_page=-1;
      }
    }
    if(full_){
      fast_loop_.start();
      const unsigned bands=(camera_patch_||camera_only_)?6U:home_text_patch_?(home_bottom_only_?1U:3U):(240U+frame_rows_-1U)/frame_rows_;
      const unsigned max_burst=touch?1U:2U;
      unsigned sent=0;
      do {
        if(camera_patch_){
          static constexpr Rect hud[]={{61,12,118,17},{62,29,116,10},{73,39,94,9},{76,184,88,20},{66,204,108,16},{82,220,76,16}};
          transmit_(display,hud[band_index_]);
        }else if(home_text_patch_){
          static constexpr Rect wells[]={{70,62,100,64},{70,126,100,50},{65,176,110,56}};
          transmit_(display,wells[home_bottom_only_?2U:band_index_]);
        }else{
          const unsigned band=center_band_(band_index_,bands);
          if(camera_only_){
            const auto r=view.windows[band];
            if(r.w)transmit_(display,{r.x,r.y,r.w,r.h});
            else last_work_us=last_render_us_=last_transfer_us_=last_transfer_pixels_=0;
          }else{
            const int y=band*frame_rows_;
            transmit_(display,{0,y,240,std::min<int>(frame_rows_,240-y)});
          }
        }
        render_us+=last_render_us_;spi_us+=last_transfer_us_;spi_pixels+=last_transfer_pixels_;
        scene_max_us_=std::max(scene_max_us_,last_work_us);
        ++band_index_;++sent;
        if(band_index_==bands){
          full_=false;shown_page=view.page;last_scene_ms=esphome::millis()-full_started_;
          ++completed_scenes;
          if(page!=view.page)++superseded_pages;
          // Never shrink to 4 rows: repeated per-label setup was the old
          // positive-feedback slowdown. Adapt only between 16 and 32 rows.
          if(!home_text_patch_){
            if(scene_max_us_>render_budget_us)strip_rows_=16;
            else if(scene_max_us_<render_budget_us/2U)strip_rows_=32;
          }
          if(policy.active()){
            previous_needle_=previous_tail_=0;previous_glow_=0;
            ceremony_trail_.reset();
            policy.primed(esphome::millis());clock_.reset(esphome::micros(),target_fps);
          }else{
            // The angle was frozen for all bands. The next ROI must erase the
            // actual committed angle, not the mathematically advanced sample.
            previous_needle_=view.needle_value;previous_tail_=view.needle_tail_value;
            previous_glow_=view.needle_glow_alpha;
            if(handoff_priming_&&policy.handoff_pending()&&view.page==0){
              bool target_changed=false;
              if(dirty){
                // Inspect only when new input arrived during this one-shot
                // baseline. A temporary home capture has no image or frame
                // buffers and is destroyed before the motion starts. Do not
                // wait for temperature-only traffic to become quiet.
                Snapshot latest;capture(latest);
                const float newest=live_progress_target(latest);
                target_changed=!std::isfinite(newest)||newest!=live_progress_target(view)||
                  latest.ready!=view.ready||latest.media_profile!=view.media_profile||
                  latest.download.preparing!=view.download.preparing||
                  latest.download.session!=view.download.session||
                  latest.status.size()!=view.status.size()||
                  (latest.status.size()==19&&latest.status[12]!=view.status[12]);
              }
              // Start only after the chosen live baseline is on the LCD.
              // A bootstrap force_refresh before this point retains the
              // one-shot intent and selects the new profile's current target.
              if(!target_changed){
                progress_.retarget(live_progress_target(view),esphome::millis(),needle_smoothing_ms);
                live_clock_active_=false;handoff_priming_=false;policy.discard_handoff();
              }
            }
          }
          break;
        }
        // This is a cooperative soft budget. Always make one band of progress;
        // send a second only when its last measured cost fits the time left.
      }while(sent<max_burst && esphome::micros()-service_started+last_work_us<render_budget_us);
      finish_service_(service_started);
      if(!full_)fast_loop_.stop();
      return;
    }
    fast_loop_.stop();
    if(policy.running()&&page==0){
      if(clock_.due(esphome::micros())){
        const float velocity=policy.velocity(now);
        if(velocity!=0)ceremony_trail_.begin(velocity>0?0.0f:100.0f,velocity>0?1:-1);
        const auto visual=ceremony_trail_.advance(policy.value(now),velocity,velocity!=0);
        const float value=visual.head,tail=visual.tail;
        const uint8_t glow=visual.glow;
        if(std::abs(value-previous_needle_)<0.03f&&std::abs(tail-previous_tail_)<0.03f&&glow==previous_glow_)return;
        const auto regions=needle_frame_regions(previous_needle_,previous_tail_,value,tail);
        view.needle_value=value;view.needle_tail_value=tail;view.needle_glow_alpha=glow;
        // Repaint every intersecting scene element, not just the background:
        // a large union may cross center labels after a slow network operation.
        transmit_effect_frame_(display,regions);
        previous_needle_=value;previous_tail_=tail;previous_glow_=glow;
        last_animation_us=esphome::micros()-service_started;
        clock_.completed(esphome::micros(),last_animation_us);
        finish_service_(service_started);
      }
      return;
    }
    if(view.page==0&&page==0&&!touch&&
       (view.download.preparing||view.flags.blink_motion||view.flags.blink_material||view.flags.blink_thermal)){
      const bool phase=((now/500U)&1U)==0;
      if(phase!=view.blink_on){
        view.blink_on=phase;
        transmit_(display,LAMP_BOUNDS);
        finish_service_(service_started);
        return; // Keep the warning blink responsive without a third ROI burst.
      }
    }
    if(view.page==0&&page==0&&shown_page==0&&!touch&&
       view.ceremony==Policy::Ceremony::NONE&&progress_.valid()){
      if(!live_clock_active_){
        if(!progress_.moving(now)&&previous_needle_==progress_.target()&&
           previous_tail_==progress_.target()&&previous_glow_==0)return;
        live_clock_.reset(esphome::micros(),target_fps);live_clock_active_=true;
      }
      // Gate BEFORE evaluating the curve/effect, not after computing a frame
      // at every 1ms loop pass. Missed deadlines are dropped by FrameClock.
      if(!live_clock_.due(esphome::micros()))return;
      const auto visual=progress_.visual(now);
      const float value=visual.head,tail=visual.tail;
      const bool changed=value!=previous_needle_||tail!=previous_tail_||visual.glow!=previous_glow_;
      if(changed){
        const auto regions=needle_frame_regions(previous_needle_,previous_tail_,value,tail);
        view.needle_value=value;view.needle_tail_value=tail;view.needle_glow_alpha=visual.glow;
        transmit_effect_frame_(display,regions);
        previous_needle_=value;previous_tail_=tail;previous_glow_=visual.glow;
        last_live_animation_us=esphome::micros()-service_started;
        live_clock_.completed(esphome::micros(),last_live_animation_us);
        finish_service_(service_started);
      }
      if(!visual.active&&value==previous_needle_&&tail==previous_tail_&&visual.glow==previous_glow_){
        progress_.settle();live_clock_active_=false;
      }
    }
  }

 private:
  void reset_progress_(){progress_.reset();live_clock_active_=false;}
  static bool same_flags_(const status::Flags &a,const status::Flags &b){
    return a.material==b.material&&a.thermal==b.thermal&&a.motion==b.motion&&
      a.error==b.error&&a.unknown==b.unknown&&a.error_unknown==b.error_unknown&&
      a.fault_pause==b.fault_pause&&a.known_stage==b.known_stage&&
      a.blink_material==b.blink_material&&a.blink_thermal==b.blink_thermal&&
      a.blink_motion==b.blink_motion&&a.label==b.label;
  }
  // Center-first completion makes the current content readable early instead
  // of drawing a long top-to-bottom wipe. Every band is still written once.
  static unsigned center_band_(unsigned i,unsigned n){
    const unsigned center=(n-1U)/2U;
    if(i==0)return center;
    return (i&1U)?center+(i+1U)/2U:center-i/2U;
  }
  void finish_service_(uint32_t started){
    last_service_us=esphome::micros()-started;
    worst_service_us=std::max(worst_service_us,last_service_us);
  }
  template<typename Display> void transmit_(Display &display,Rect r){
    const uint32_t started=esphome::micros();
    last_render_us_=last_transfer_us_=last_transfer_pixels_=0;
    if(!canvas_.begin(r.x,r.y,r.w,r.h))return;
    draw(canvas_);
    const uint32_t rendered=esphome::micros();
    display.draw_pixels_at(canvas_.x(),canvas_.y(),canvas_.width(),canvas_.height(),
                          canvas_.pixels(),esphome::display::COLOR_BITNESS_565,true);
    const uint32_t finished=esphome::micros();
    last_render_us_=rendered-started;last_transfer_us_=finished-rendered;
    last_transfer_pixels_=canvas_.pixel_count();
    last_work_us=finished-started;
    worst_work_us=std::max(worst_work_us,last_work_us);
  }
  template<typename Display> void transmit_effect_frame_(Display &display,const NeedleRegions &regions){
    last_effect_render_us=last_effect_transfer_us=last_effect_pixels=0;
    for(unsigned i=0;i<regions.count;++i){
      transmit_(display,regions.rects[i]);
      last_effect_render_us+=last_render_us_;last_effect_transfer_us+=last_transfer_us_;
      last_effect_pixels+=last_transfer_pixels_;
    }
  }
  StripCanvas canvas_;
  FrameClock clock_;
  FrameClock live_clock_;
  ProgressNeedle progress_;
  NeedleTrail ceremony_trail_;
  std::string progress_profile_,progress_job_;
  bool progress_download_mode_{false};
  uint32_t progress_download_session_{0};
  bool live_clock_active_{false};
  bool handoff_priming_{false};
  float handoff_origin_{0};
  esphome::HighFrequencyLoopRequester fast_loop_;
  bool camera_patch_{false},camera_only_{false};
  bool full_{false},force_{true},home_text_patch_{false},home_bottom_only_{false};
  unsigned band_index_{0},strip_rows_{32},frame_rows_{32};
  uint32_t full_started_{0},last_full_start_{0},scene_max_us_{0};
  uint32_t last_render_us_{0},last_transfer_us_{0},last_transfer_pixels_{0};
  float previous_needle_{0},previous_tail_{0};
  uint8_t previous_glow_{0};
  bool cache_valid_{false},cache_ready_{false};
  uint8_t cache_operation_context_{0};
  std::string cache_ps_,cache_stage_,cache_error_,cache_step_;
  status::Flags live_flags_{};
};
inline Runtime ui;
}  // namespace printsphere
