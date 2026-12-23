#include "components/printsphere_bambu/bambu_protocol.h"
#include "printsphere_sources.h"
#include "printsphere_status.h"
#include "printsphere_focus.h"
#include <cassert>
#include <cstring>
#include <iostream>

using namespace printsphere;
using F=DirectSources::Field;
struct CountingSources : DirectSources {
  size_t core_calls{0}, ams_calls{0}, tray_calls{0}, external_calls{0};
  void reset_counts() { core_calls=ams_calls=tray_calls=external_calls=0; }
  bool set(size_t p, Field f, const std::string &value) {
    ++core_calls; return DirectSources::set(p,f,value);
  }
  bool set_ams(size_t p,size_t u,AmsField f,const std::string &value) {
    ++ams_calls; return DirectSources::set_ams(p,u,f,value);
  }
  bool set_tray(size_t p,size_t u,size_t t,TrayField f,const std::string &value) {
    ++tray_calls; return DirectSources::set_tray(p,u,t,f,value);
  }
  bool set_external(size_t p,size_t t,TrayField f,const std::string &value) {
    ++external_calls; return DirectSources::set_external(p,t,f,value);
  }
};
struct Fixture {
  CountingSources sources;
  AutoFocus focus;
  bambu::Decoder decoder;
  uint32_t now{0};
  Fixture() { sources.configure_transport(9,true); sources.select(9); }
  void receive(const char *json) {
    const auto result=decoder.ingest(json,std::strlen(json));
    if(result!=bambu::DecodeResult::ACCEPTED){
      std::cerr<<"Supported synthetic telemetry was rejected, result="<<unsigned(result)<<'\n';
      std::exit(20);
    }
    sources.link_direct(9,true);
    focus.link(sources.linked(),++now);
    bambu::emit_snapshot(9,decoder.snapshot(),sources,focus,now);
  }
  status::Flags flags()const {
    const auto p=sources.status_packet(false),f=sources.filament_packet();
    return status::classify_with_filament(p[1],p[2],p[13],sources.ready(),f[1],sources.operation_context());
  }
};

static void manual_stage_after_terminal() {
  for(int initial_stage:{0,13}) {
    Fixture f;
    f.receive(initial_stage==0 ?
      R"({"print":{"msg":0,"gcode_state":"RUNNING","stg_cur":0,"hms":[],"print_error":0}})" :
      R"({"print":{"msg":0,"gcode_state":"RUNNING","stg_cur":13,"hms":[],"print_error":0}})");
    f.receive(R"({"print":{"msg":1,"gcode_state":"FINISH","stg_cur":13}})");
    assert(f.flags().motion==status::Motion::NONE);
    f.receive(R"({"print":{"msg":1,"gcode_state":"FINISH","stg_cur":255}})");
    assert(f.flags().motion==status::Motion::NONE);
    f.receive(R"({"print":{"msg":1,"stg_cur":13}})");
    assert(f.flags().motion==status::Motion::HOME&&f.flags().blink_motion);
    assert(std::strcmp(f.flags().label,"HOMING")==0);
    f.receive(R"({"print":{"msg":1,"stg_cur":255}})");
    f.receive(R"({"print":{"msg":1,"gcode_state":"FINISH","home_flag":7}})");
    assert(f.flags().motion==status::Motion::NONE); // Homed bits do not report a new operation.
    f.sources.link_direct(9,false);
    assert(!f.sources.ready());
    f.decoder.reset(false,2);
    f.receive(R"({"print":{"msg":0,"gcode_state":"FINISH","stg_cur":13}})");
    assert(f.flags().motion==status::Motion::NONE);
  }
  Fixture cold;
  cold.receive(R"({"print":{"msg":0,"gcode_state":"FINISH","stg_cur":13}})");
  assert(cold.flags().motion==status::Motion::NONE);
  std::cout<<"PASS real Decoder->atomic emitter->Sources->classifier: terminal same-frame baseline, later explicit HOME, cold/reconnect retained rejection and no homed-bit inference.\n";
}

static void download_deltas_and_rotation() {
  Fixture f;
  f.receive(R"({"print":{"msg":0,"gcode_state":"PREPARE","stg_cur":255,"gcode_file_prepare_percent":100,"mc_percent":88}})");
  assert(f.sources.download_view().preparing&&f.sources.download_view().percent<0&&
         !std::isfinite(f.sources.download_view().target()));
  f.receive(R"({"print":{"msg":1,"gcode_file_prepare_percent":40}})");
  assert(f.sources.download_view().verified&&f.sources.download_view().percent==40);
  f.receive(R"({"print":{"msg":1,"gcode_file_prepare_percent":100}})");
  assert(f.sources.download_view().percent==100);
  f.receive(R"({"print":{"msg":1,"gcode_state":"RUNNING","stg_cur":0,"mc_percent":1}})");
  assert(!f.sources.download_view().preparing);
  const auto generation=f.sources.connection_generation();
  const auto previous=f.sources.value(F::PROGRESS);
  f.decoder.begin_connection();
  assert(f.sources.ready()&&f.sources.value(F::PROGRESS)==previous);
  f.receive(R"({"print":{"msg":0,"gcode_state":"RUNNING","stg_cur":0,"mc_percent":2}})");
  assert(f.sources.value(F::PROGRESS)=="2.00"&&f.sources.connection_generation()==generation);
  assert(!f.sources.ready(0)&&f.sources.allocated_printers()==1);
  assert(!f.sources.can_command("pause")); // No invented HA command capability in LAN-only slot.
  std::cout<<"PASS exact download deltas, cold100 remains unknown, rotation preserves cache, slot10 isolation and no invented control.\n";
}

static void scoped_ams_emission() {
  Fixture f;
  std::string baseline=R"({"print":{"msg":0,"gcode_state":"IDLE","ams":{"tray_now":"0","ams":[)";
  for(unsigned u=0;u<4;++u) {
    if(u)baseline+=',';
    baseline+="{\"id\":"+std::to_string(u)+R"(,"temp":40,"humidity_raw":29,"dry_time":0,"tray":[)";
    for(unsigned t=0;t<4;++t){
      if(t)baseline+=',';
      baseline+="{\"id\":"+std::to_string(t)+R"(,"tray_type":"PLA","tray_color":"FF0011FF","remain":42,"state":5})";
    }
    baseline+="]}";
  }
  baseline+=R"(]},"vir_slot":[{"id":255,"tray_type":"TPU"},{"id":254,"tray_type":"PETG"}]}})";
  f.receive(baseline.c_str());
  assert(f.sources.ams_packet(0)[8]=="1" && f.sources.ams_packet(1)[8]=="0");
  f.sources.reset_counts();
  f.receive(R"({"print":{"msg":1,"ams":{"tray_now":"5"}}})");
  assert(f.sources.ams_calls==0 && f.sources.tray_calls==16 && f.sources.external_calls==2);
  assert(f.sources.core_calls==1);
  assert(f.sources.ams_packet(0)[8]=="0" && f.sources.ams_packet(1)[12]=="1");
  assert(f.sources.ams_packet(0)[2]=="40.00" && f.sources.ams_packet(0)[7]=="42");
  std::cout<<"PASS ACTIVE_TRAY-only emission: 19 setters (1 core, 16 active, 2 external active), versus baseline 121.\n";

  f.sources.reset_counts();
  f.receive(R"({"print":{"msg":1,"ams":{"ams":[{"id":2,"temp":41}]}}})");
  assert(f.sources.ams_calls==3 && f.sources.tray_calls==0 && f.sources.external_calls==0);
  assert(f.sources.ams_packet(2)[2]=="41.00" && f.sources.ams_packet(2)[3]=="29");
  f.sources.reset_counts();
  f.receive(R"({"print":{"msg":1,"ams":{"ams":[{"id":2,"tray":[{"id":3,"remain":30}]}]}}})");
  assert(f.sources.ams_calls==0 && f.sources.tray_calls==6 && f.sources.external_calls==0);
  assert(f.sources.ams_packet(2)[19]=="30" && f.sources.ams_packet(2)[17]=="PLA");
  assert(f.sources.ams_packet(0)[7]=="42");
  f.sources.reset_counts();
  f.receive(R"({"print":{"msg":1,"vir_slot":[{"id":254,"tray_type":"ABS"}]}})");
  assert(f.sources.ams_calls==0 && f.sources.tray_calls==0 && f.sources.external_calls==6);
  std::cout<<"PASS sparse observation scopes: one AMS temperature -> 3 setters; one tray -> 6; one external holder -> 6.\n";

  f.sources.reset_counts();
  f.receive(R"({"print":{"msg":1,"ams":{"ams_exist_bits":"b"}}})");
  assert(f.sources.ams_calls==3 && f.sources.tray_calls==24);
  assert(f.sources.ams_packet(2)[1]=="0" && f.sources.ams_packet(2)[17]=="unknown");
  assert(f.sources.ams_packet(0)[1]=="1");
  f.receive(R"({"print":{"msg":1,"ams":{"tray_exist_bits":"0"}}})");
  assert(f.sources.ams_packet(0)[5]=="Empty" && f.sources.ams_packet(1)[9]=="Empty");
  assert(f.sources.ams_packet(0)[7]=="-1" && f.sources.ams_packet(1)[11]=="-1");

  // Rotation retains the decoder but Sources can expire and clear its values.
  // The first accepted report must restore cached units, even when this report
  // only mentions the state and carries no fresh AMS observations.
  f.sources.link_direct(9,false);
  f.decoder.begin_connection();
  f.sources.reset_counts();
  f.receive(R"({"print":{"msg":0,"gcode_state":"IDLE"}})");
  assert(f.sources.ams_calls==12 && f.sources.tray_calls==96 && f.sources.external_calls==12);
  assert(f.sources.ams_packet(0)[2]=="40.00" && f.sources.ams_packet(2)[1]=="0");
  f.sources.reset_counts();
  f.receive(R"({"print":{"msg":1,"ams":{"tray_now":"254"}}})");
  assert(f.sources.external_packet()[1]=="TPU" && f.sources.external_packet()[3]=="1");
  assert(f.sources.ams_calls==0 && f.sources.tray_calls==16 && f.sources.external_calls==2);
  std::cout<<"PASS unit removal, tray clearing, both external holders and complete first-connection cached replay.\n";
}

static void h2c_advisory(){
  DirectSources s;s.configure_transport(0,true);s.select(0);s.link_direct(0,true);
  s.set(0,F::STATUS,"running");s.set(0,F::HMS,"on");s.set(0,F::PRINT_ERROR,"off");
  s.set(0,F::HMS_COUNT,"1");s.set(0,F::HMS_CODE_1,"HMS_0500_0600_0002_0005");
  assert(s.error_state(0)==0&&s.status_packet(false)[13]=="0");
  s.set(0,F::HMS_COUNT,"2");s.set(0,F::HMS_CODE_2,"HMS_0500_0600_0002_0006");
  assert(s.error_state(0)==0);
  for(auto state:{"finish","idle","prepare","running"}){
    s.set(0,F::STATUS,state);
    s.set(0,F::HMS_CODE_1,"HMS_0500_0600_0002_0006");
    s.set(0,F::HMS_CODE_2,"HMS_0500_0600_0002_0005");
    assert(s.h2c_notice(0)&&s.error_state(0)==0&&s.status_packet(false)[13]=="0");
    s.set(0,F::HMS_COUNT,"3");assert(s.error_state(0)==1);
    s.set(0,F::HMS_COUNT,"2");
  }
  s.set(0,F::HMS_CODE_2,"HMS_0300_0100_0001_0007");assert(s.error_state(0)==1);
  s.set(0,F::HMS_COUNT,"1");s.set(0,F::PRINT_ERROR,"on");assert(s.error_state(0)==1);
  s.set(0,F::PRINT_ERROR,"off");s.set(0,F::STATUS,"pause");assert(s.error_state(0)==1);
}
int main(){h2c_advisory();manual_stage_after_terminal();download_deltas_and_rotation();scoped_ams_emission();}
