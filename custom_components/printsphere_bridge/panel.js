class PrintSpherePanel extends HTMLElement {
  constructor() {
    super();
    this.attachShadow({mode:"open"}).innerHTML = `
      <style>
        :host{display:block;overflow:auto;height:100%;background:var(--primary-background-color);color:var(--primary-text-color)}
        main{max-width:1120px;margin:auto;padding:20px}
        header{display:flex;align-items:center;gap:12px;flex-wrap:wrap}
        h1{font-size:22px;margin:8px 0}small{color:var(--secondary-text-color)}
        input,select,button{font:inherit;color:inherit;background:var(--card-background-color);border:1px solid var(--divider-color);border-radius:12px;padding:12px;max-width:100%;box-sizing:border-box}
        select{flex:1;min-width:160px}section{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(300px,100%),1fr));gap:8px}
        button{text-align:left;cursor:pointer;display:flex;align-items:center;justify-content:space-between;gap:12px;overflow-wrap:anywhere}
        button:hover{border-color:var(--primary-color)}b{color:var(--primary-color);font-weight:500}p{line-height:1.5}
      </style>
      <main><header><ha-menu-button></ha-menu-button><img src="/api/brands/integration/printsphere_bridge/icon.png" width="38" height="38" alt="PrintSphere C3"><h1>PrintSphere</h1><select aria-label="프린터"></select>
      <input type="search" placeholder="기능 또는 엔터티 검색"><button>새로고침</button></header>
      <p role="status">프린터를 불러오는 중입니다.</p><div></div></main>`;
    this.pick=this.shadowRoot.querySelector("select");
    this.search=this.shadowRoot.querySelector("input");
    this.info=this.shadowRoot.querySelector("p");
    this.grid=this.shadowRoot.querySelector("div");
    this.search.oninput=this.pick.onchange=()=>this.draw();
    this.shadowRoot.querySelector("button").onclick=()=>this.load();
    this.rows=new Map();
  }
  set hass(value) {
    this.h=value;
    this.shadowRoot.querySelector("ha-menu-button").hass=value;
    if(!this.started){this.started=true;this.load();}
    for(const [id,row] of this.rows) this.update(id,row);
  }
  set narrow(value){this.shadowRoot.querySelector("ha-menu-button").narrow=value;}
  async load(){
    try {
      const list=await this.h.callWS({type:"config/entity_registry/list"});
      const groups=new Map();
      for(const e of list){
        if(e.disabled_by || !["moonraker","printsphere_bridge"].includes(e.platform))continue;
        const key=e.config_entry_id||e.device_id;
        if(!key)continue;
        if(!groups.has(key))groups.set(key,[]);
        groups.get(key).push(e);
      }
      this.groups=groups;
      const previous=this.pick.value;
      this.pick.replaceChildren();
      for(const [key,items] of groups){
        const e=items.find(i=>i.entity_id.includes("current_print_state"))||items[0];
        const dev=this.h.devices?.[e.device_id];
        const name=dev?.name_by_user||dev?.name||e.entity_id.replace(/^sensor\.|_current_print_state$/g,"");
        const area=this.h.areas?.[dev?.area_id]?.name;
        const suffix=e.entity_id.match(/_current_print_state_(\d+)$/)?.[1];
        const extra=area?" · "+area:suffix?" · #"+suffix:"";
        this.pick.add(new Option(name+extra,key));
      }
      if(groups.has(previous))this.pick.value=previous;
      this.draw();
    }catch{this.info.textContent="엔터티 목록을 읽지 못했습니다. 관리자 권한을 확인하세요.";}
  }
  draw(){

    const items=this.groups?.get(this.pick.value)||[];
    const q=this.search.value.trim().toLowerCase();
    this.rows.clear();this.grid.replaceChildren();
    const source=items.find(e=>e.entity_id.endsWith("_k2_plus_camera"));
    const relay=source && Object.keys(this.h.states).find(id=>id.startsWith("camera.") &&
      this.h.states[id].attributes.printsphere_source===source.entity_id);
    if(relay){
      const open=document.createElement("button");
      open.textContent="K2 Plus · HA 서버 라이브 카메라";
      open.onclick=()=>this.dispatchEvent(new CustomEvent("hass-more-info",{detail:{entityId:relay},bubbles:true,composed:true}));
      this.grid.append(open);
    }
    const sections=new Map();
    for(const {entity_id:id} of items){
      if(relay && source.entity_id===id)continue;
      const state=this.h.states[id];
      const title=state?.attributes.friendly_name||id;
      if(!(title+" "+id).toLowerCase().includes(q))continue;
      const domain=id.split(".")[0];
      const label=({camera:"카메라",image:"이미지",number:"설정값",light:"조명",button:"버튼 및 매크로",switch:"스위치",sensor:"센서",binary_sensor:"상태"})[domain]||domain;
      if(!sections.has(label)){
        const heading=document.createElement("h3");heading.textContent=label;
        const section=document.createElement("section");
        this.grid.append(heading,section);sections.set(label,section);
      }
      const row=document.createElement("button");
      row.title=id;row.append(document.createTextNode(title),document.createElement("b"));
      row.onclick=()=>this.dispatchEvent(new CustomEvent("hass-more-info",{detail:{entityId:id},bubbles:true,composed:true}));
      sections.get(label).append(row);this.rows.set(id,row);this.update(id,row);
    }
    this.info.textContent=this.rows.size+"개 항목 · 선택하면 HA 상세 창에서 확인하거나 조작할 수 있습니다.";
  }
  update(id,row){
    const s=this.h.states[id];
    if(row.lastState===s && row.ready)return;
    row.ready=true;row.lastState=s;row.disabled=!s;
    row.lastChild.textContent=s?this.h.formatEntityState(s):"연결 대기";
  }
}
if(!customElements.get("printsphere-panel"))customElements.define("printsphere-panel",PrintSpherePanel);
