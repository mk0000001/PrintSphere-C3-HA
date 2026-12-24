#!/usr/bin/env python3
"""Compile the actual device.yaml media admission/cancellation/callback lambdas.

Only hardware, transport and source interfaces are stubs. The scheduling
conditions being checked are read directly from the delivered YAML.
"""
from pathlib import Path
import os
import argparse
import hashlib
import re
import subprocess
import tempfile
import yaml


class Loader(yaml.SafeLoader):
    pass


Loader.add_multi_constructor("!", lambda loader, tag, node: loader.construct_scalar(node))
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--package", type=Path, default=Path(__file__).resolve().parents[1])
args = parser.parse_args()
PACKAGE = args.package.resolve()
config = yaml.load((PACKAGE / "device.yaml").read_text(), Loader=Loader)
lambdas = [item["lambda"] for interval in config["interval"] for item in interval.get("then", []) if isinstance(item, dict) and "lambda" in item]
media = next(value for value in lambdas if "media_retry_active" in value)
media = re.sub(r"\$\{([^}]+)\}", lambda m: str(config["substitutions"][m[1]]), media)
assert "${" not in media
on_loop = config["esphome"]["on_loop"]["then"][0]["lambda"]
release = on_loop[on_loop.index("const bool media_owned="):on_loop.index("auto &info=printsphere::info_carousel;")]
pause = next(line.strip() for line in on_loop.splitlines() if "id(bambu_lan).set_paused(" in line)
finish = config["printsphere_image"]["on_finished"][0]["lambda"]
error = config["printsphere_image"]["on_error"][0]["lambda"]
# The renderer must require both a matching captured generation and a loaded
# frame; otherwise a sliced scene can consume a newer image mid-scene.
def all_lambdas(value):
    if isinstance(value, dict):
        for key, child in value.items():
            if key == "lambda" and isinstance(child, str):
                yield child
            else:
                yield from all_lambdas(child)
    elif isinstance(value, list):
        for child in value:
            yield from all_lambdas(child)


boot = next(value for value in all_lambdas(config) if "info.image_available=" in value)
center = re.search(r"info\.image_available=(.*?);", boot).group(1)
assert "image_generation" in center and "is_loaded" in center

PRE = r'''
#include <cassert>
#include <cstdint>
#include <iostream>
#include <map>
#include <string>
#include <limits>
static uint32_t clock_ms=10000;
uint32_t millis(){return clock_ms;}
struct Flag {bool state=true;};
struct Light {struct {bool on=true; bool is_on()const{return on;}} current_values;};
struct Thumb {
  uint32_t frame_crc()const{return 123;}
  bool idle=true,admitted=true,start_ok=true,loaded=false;uint32_t gen=0;
  unsigned native_requests=0,legacy_requests=0,releases=0;uint16_t resolution=128,requested_resolution=0;std::string url;
  void set_resolution(uint16_t r){resolution=r;}
  bool network_idle()const{return idle;}
  bool can_start_native()const{return admitted;}
  bool can_start()const{return admitted;}
  bool request_native(const std::string& u){++native_requests;return request(u,false);}
  bool request(const std::string& u,bool legacy=true){if(legacy)++legacy_requests;requested_resolution=resolution;url=u;++gen;loaded=false;idle=!start_ok;return start_ok;}
  void release(){++releases;++gen;loaded=false;}
  uint32_t generation()const{return gen;}
  bool is_loaded()const{return loaded;}
  const char*status()const{return start_ok?"Image ready / native":"Image failed fixture";}
}thumb;
struct Lan {
  uint32_t age=UINT32_MAX;uint32_t age_ms(unsigned)const{return age;}
  bool paused=false,ack=true,active=false;unsigned pause_calls=0;
  void set_paused(bool p){paused=p;if(p)++pause_calls;}
  bool network_idle()const{return ack&&!active;}
}bambu_lan;
namespace printsphere {
struct DirectSources {
  enum class Field{COVER_NATIVE_URL,COVER_URL,CAMERA_URL,COVER_STAMP};
  std::map<Field,std::string> fields;std::string name="H2C";
  std::string value(Field f)const{auto it=fields.find(f);return it==fields.end()?std::string():it->second;}
  std::string profile_name()const{return name;}
}sources;
struct Policy {bool active_=false,pending_=false;bool active()const{return active_;}bool pending()const{return pending_;}};
struct Snapshot {bool direct_lan=true;bool image_ready=false;uint32_t image_generation=0;std::string media_profile="H2C";};
struct UI {bool ota=false,allowed=true;Policy policy;Snapshot view;mutable bool background_native=false;mutable int requested_page=-1;
 bool busy() const{return false;}
 bool media_allowed(int pg,bool native=false)const{requested_page=pg;background_native=native;return allowed;}}ui;
struct Settings {std::string ha_base_url="https://ha.example/";}printer_settings;
bool ha_connected=true;
bool has_ha_client(int){return ha_connected;}
}
Flag center_image;Light lcd_backlight;int ha_api=0,page=0,image_page=-1;
bool auto_sleeping=false,previous_error=false,touching=false,image_busy=false,image_ok=false,dirty=false;
bool media_need_network=false,media_native=false,media_retry_active=false;
uint32_t last_touch_ms=0,image_last=0,media_acquire_started=0,media_retry_at=0;
std::string image_profile,image_revision,media_profile,media_revision,media_url,media_reason;
#define id(x) (x)
'''

POST = r'''
using F=printsphere::DirectSources::Field;
void reset(){
  clock_ms=10000;thumb=Thumb{};bambu_lan=Lan{};printsphere::sources=printsphere::DirectSources{};
  printsphere::sources.fields={{F::COVER_NATIVE_URL,"/api/printsphere_bridge/rgb565/image.fixture?token=fixture"},
    {F::COVER_URL,"/api/image_proxy/image.source?token=source"},{F::CAMERA_URL,"/api/camera_proxy/camera.source?token=camera"},{F::COVER_STAMP,"2026-12-09T00:00:00"}};
  printsphere::ui=printsphere::UI{};printsphere::ha_connected=true;
  center_image.state=true;lcd_backlight.current_values.on=true;page=0;image_page=-1;
  auto_sleeping=previous_error=touching=image_busy=image_ok=dirty=media_need_network=media_native=media_retry_active=false;
  last_touch_ms=image_last=media_acquire_started=media_retry_at=0;
  image_profile.clear();image_revision.clear();media_profile.clear();media_revision.clear();media_url.clear();media_reason.clear();
}
void finish_transport(){thumb.idle=true;thumb.loaded=true;finish_callback();}
int main(){
  // Exact native 48px center URL, live pause handshake before acquisition,
  // one retained image through carousel changes, no once-per-second refetch.
  reset();media_tick();assert(thumb.native_requests==1&&thumb.url.ends_with("&size=48")&&image_page==0&&image_busy);
  assert(bambu_lan.pause_calls&&media_need_network);update_pause();assert(bambu_lan.paused);
  finish_transport();update_pause();assert(image_ok&&!image_busy&&!media_need_network&&!bambu_lan.paused);
  printsphere::ui.view.image_ready=true;printsphere::ui.view.image_generation=thumb.gen;
  assert(center_image_visible());
  clock_ms+=1000;media_tick();assert(thumb.native_requests==1&&thumb.loaded&&!media_need_network);
  // A page-size change uses the large native image; a camera keeps its
  // existing camera proxy path and requests an appropriately small snapshot.
  reset();page=7;media_tick();assert(thumb.url.ends_with("&size=128")&&thumb.native_requests==1);
  reset();page=8;media_tick();assert(thumb.native_requests==1&&thumb.requested_resolution==152&&thumb.url.ends_with("/api/printsphere_bridge/rgb565/camera.source?token=camera&size=152&view=wide&after=123"));
  // Regression: the same original HA cover must work on the automatic center
  // and on a manually selected cover page, without requiring Bridge attributes.
  reset();printsphere::sources.fields[F::COVER_NATIVE_URL]="";media_tick();
  assert(thumb.legacy_requests==1&&image_busy&&image_page==0&&thumb.requested_resolution==48);
  assert(!printsphere::ui.background_native);
  finish_transport();clock_ms+=1000;media_tick();assert(thumb.legacy_requests==1&&image_ok);
  page=7;release_tick();media_tick();
  assert(thumb.legacy_requests==2&&thumb.requested_resolution==128&&image_page==7);
  finish_transport();page=0;release_tick();media_tick();
  assert(thumb.legacy_requests==3&&thumb.requested_resolution==48&&image_page==0);
  // A Klipper/camera cover is also resized to the center request, while camera
  // page8 keeps the large snapshot request. Native always wins if present.
  reset();printsphere::sources.fields[F::COVER_NATIVE_URL]="";
  printsphere::sources.fields[F::COVER_URL]="/api/camera_proxy/camera.thumbnail?token=source";
  media_tick();assert(thumb.legacy_requests==1&&thumb.url.ends_with("&width=48&height=48")&&thumb.requested_resolution==48);
  reset();media_tick();assert(thumb.native_requests==1&&!thumb.legacy_requests&&thumb.requested_resolution==48&&printsphere::ui.background_native);
  reset();page=7;media_tick();assert(thumb.native_requests==1&&thumb.requested_resolution==128&&printsphere::ui.background_native);
  reset();page=8;media_tick();assert(printsphere::ui.background_native);
  finish_transport();clock_ms+=400;media_tick();assert(thumb.native_requests==1);
  thumb.loaded=false;media_tick();assert(thumb.native_requests==2);
  finish_transport();thumb.loaded=false;clock_ms+=45000;media_tick();assert(media_need_network&&thumb.native_requests==3);
  finish_transport();thumb.loaded=false;clock_ms+=5000;media_tick();assert(!media_need_network&&thumb.native_requests==3);
  clock_ms+=3500;media_tick();assert(thumb.native_requests==4);
  finish_transport();thumb.loaded=false;bambu_lan.age=145000;clock_ms+=9000;media_tick();
  assert(thumb.native_requests==5&&media_need_network);
  finish_transport();thumb.loaded=false;printsphere::display_schedule.reset_camera();media_tick();
  assert(thumb.native_requests==5&&!media_need_network);
  clock_ms+=800;bambu_lan.age=120;media_tick();assert(thumb.native_requests==6);
  // Unsupported/missing endpoints must still release admission without a
  // request. Accept only the exact relative HA proxies, never arbitrary URLs.
  for(const std::string bad:{"", "https://other.example/image.png", "/api/image_proxy/bad?token=x", "/api/image_proxy/image.test"}){
    reset();printsphere::sources.fields[F::COVER_NATIVE_URL]="";printsphere::sources.fields[F::COVER_URL]=bad;
    media_tick();assert(!thumb.native_requests&&!thumb.legacy_requests&&!media_need_network);
  }
  reset();printsphere::sources.fields[F::COVER_NATIVE_URL]="https://other.example/raw?token=x";media_tick();
  assert(thumb.legacy_requests==1&&!thumb.native_requests); // Valid HA proxy remains the fallback.

  // Heap refusal cannot retain the LAN pause lease forever, even with no
  // current image owner. A separate retry timer bounds attempts to once/30s.
  reset();thumb.admitted=false;media_tick();assert(media_retry_active&&!media_need_network&&!thumb.native_requests);
  update_pause();assert(!bambu_lan.paused);thumb.admitted=true;
  clock_ms+=29999;media_tick();assert(!thumb.native_requests&&!media_need_network);
  ++clock_ms;media_tick();assert(thumb.native_requests==1&&image_busy);
  // Millis rollover retains the same cooldown; no signed/zero sentinel bug.
  reset();clock_ms=std::numeric_limits<uint32_t>::max()-5000;thumb.admitted=false;media_tick();
  thumb.admitted=true;clock_ms+=29999;media_tick();assert(!thumb.native_requests);
  ++clock_ms;media_tick();assert(thumb.native_requests==1);
  // Every pre-start deferral clears a prior lease even before ownership has
  // been assigned: UI busy, error, touch, quiet time, HA loss, page/sleep/OTA.
  for(int reason=0;reason<10;++reason){
    reset();media_need_network=true;media_acquire_started=1000;bambu_lan.paused=true;
    switch(reason){case 0:printsphere::ui.allowed=false;break;case 1:previous_error=true;break;
      case 2:touching=true;break;case 3:last_touch_ms=clock_ms;break;case 4:printsphere::ha_connected=false;break;
      case 5:page=11;break;case 6:auto_sleeping=true;break;case 7:lcd_backlight.current_values.on=false;break;
      case 8:printsphere::ui.ota=true;break;case 9:printsphere::sources.fields[F::COVER_NATIVE_URL]="";printsphere::sources.fields[F::COVER_URL]="";break;}
    media_tick();assert(!media_need_network&&!media_acquire_started&&!thumb.native_requests);
    update_pause();assert(bambu_lan.paused==printsphere::ui.ota);
  }
  // A slow/in-progress MQTT close is bounded; no simultaneous HTTP startup.
  reset();bambu_lan.active=true;bambu_lan.ack=false;media_tick();assert(media_need_network&&!thumb.native_requests);
  clock_ms+=9999;media_tick();assert(media_need_network&&!thumb.native_requests);
  ++clock_ms;media_tick();assert(media_retry_active&&!media_need_network&&!thumb.native_requests);
  update_pause();assert(!bambu_lan.paused);
  // Native worker cancellation is asynchronous. False image_busy must not
  // permit MQTT until the worker actually closes its socket and task.
  reset();media_tick();touching=true;release_tick();assert(!image_busy&&!image_ok&&!media_need_network&&thumb.releases==1);
  update_pause();assert(bambu_lan.paused&&!thumb.network_idle());
  thumb.idle=true;update_pause();assert(!bambu_lan.paused);
  // Ownership release on page/profile/HA/power changes removes cached frames.
  for(int reason=0;reason<5;++reason){
    reset();media_tick();finish_transport();
    switch(reason){case 0:page=11;break;case 1:printsphere::sources.name="A1-1";break;
      case 2:printsphere::ha_connected=false;break;case 3:lcd_backlight.current_values.on=false;break;case 4:center_image.state=false;break;}
    release_tick();assert(!thumb.loaded&&!image_ok&&image_page==-1&&!media_need_network);
  }
  // A frozen renderer snapshot cannot use a replaced/freed image generation.
  reset();media_tick();finish_transport();printsphere::ui.view.image_ready=true;printsphere::ui.view.image_generation=thumb.gen;
  assert(center_image_visible());++thumb.gen;assert(!center_image_visible());
  printsphere::ui.view.image_generation=thumb.gen;thumb.loaded=false;assert(!center_image_visible());
  // Immediate worker/connection admission failure arms the same cooldown.
  reset();thumb.start_ok=false;media_tick();assert(media_retry_active&&!media_need_network&&!image_busy&&thumb.native_requests==1);
  clock_ms+=1000;media_tick();assert(thumb.native_requests==1);
  reset();media_tick();thumb.idle=true;error_callback();update_pause();assert(!image_ok&&!image_busy&&!media_need_network&&!bambu_lan.paused);
  std::cout<<"PASS actual YAML media scheduling: center native/proxy48 and cover128/camera routes, native-only background admission, invalid URL rejection, retained center cache, LAN pause-before-admission, low-heap/network cooldown incl rollover, ten deferrals clear lease, asynchronous cancellation retains pause until cleanup, ownership release, image-generation guards, immediate/async failure callbacks.\n";
}
'''

source = (PACKAGE / "printsphere_schedule.h").read_text() + "\n" + PRE + "\nvoid media_tick(){\n" + media + "\n}\n"
source += "void update_pause(){auto &ui=printsphere::ui;\n" + pause + "\n}\n"
source += "void release_tick(){auto &ui=printsphere::ui;auto &sources=printsphere::sources;const uint32_t now=millis();const bool visible=!auto_sleeping&&lcd_backlight.current_values.is_on();struct{bool error=false;}flags;\n" + release + "\n}\n"
source += "void finish_callback(){" + finish + "}\nvoid error_callback(){" + error + "}\n"
source += "bool center_image_visible(){return " + center + ";}\n" + POST
print("Production YAML SHA256:", hashlib.sha256((PACKAGE / "device.yaml").read_bytes()).hexdigest(), flush=True)
print("Production media lambda SHA256:", hashlib.sha256(media.encode()).hexdigest(), flush=True)
with tempfile.TemporaryDirectory(prefix="printsphere-media-admission-") as directory:
    directory = Path(directory)
    cpp = directory / "media.cpp"
    cpp.write_text(source)
    binary = directory / "media"
    subprocess.run(["g++", "-std=c++20", "-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-sanitize-recover=all", str(cpp), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0"), check=True)
