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
        nav{display:flex;gap:8px;flex-wrap:wrap;margin:12px 0}
        nav button[aria-pressed=true]{background:var(--primary-color);color:var(--text-primary-color,#fff)}
        .preview{width:76px;height:62px;object-fit:contain;border-radius:8px}
        .media{justify-content:flex-start;min-height:78px}
        .media b{margin-left:auto;font-size:13px}
      </style>
      <main><header><ha-menu-button></ha-menu-button><svg role="img" aria-label="PrintSphere C3" viewBox="0 0 128 128" width="38" height="38">
<circle cx="64" cy="64" r="64" fill="#0b1d33"/>
<path fill="#f6fbff" d="M44 17h40v12H44zm-4 18h48L70 55H58z"/>
<path fill="#41efcb" d="M18 61Q64 81 110 61Q110 69 108 75Q64 94 20 75Q18 69 18 61Z"/>
<path fill="#31c6ef" d="M24 84Q64 99 104 84Q99 94 90 100Q64 109 38 100Q29 94 24 84Z"/>
</svg><h1>PrintSphere</h1><select aria-label="프린터"></select>
      <input type="search" placeholder="기능 또는 엔터티 검색"><button>새로고침</button></header>
      <nav aria-label="표시 항목"><button data-tab="all" aria-pressed="true">전체</button><button data-tab="camera" aria-pressed="false">카메라</button><button data-tab="cover" aria-pressed="false">커버 이미지</button></nav>
      <p role="status">프린터를 불러오는 중입니다.</p><div></div></main>`;
    this.pick=this.shadowRoot.querySelector("select");
    this.search=this.shadowRoot.querySelector("input");
    this.info=this.shadowRoot.querySelector("p");
    this.grid=this.shadowRoot.querySelector("div");
    this.search.oninput=this.pick.onchange=()=>this.draw();
    this.shadowRoot.querySelector("button").onclick=()=>this.load();
    this.rows=new Map();
    this.tab="all";
    for(const button of this.shadowRoot.querySelectorAll("nav button")){
      button.onclick=()=>{
        this.tab=button.dataset.tab;
        for(const item of this.shadowRoot.querySelectorAll("nav button"))
          item.setAttribute("aria-pressed",String(item===button));
        this.draw();
      };
    }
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
        if(items[0].platform==="printsphere_bridge"){
          this.pick.add(new Option("PrintSphere · 프린터 슬롯",key));
          continue;
        }
        const e=items.find(i=>i.entity_id.includes("current_print_state"))||items[0];
        const dev=this.h.devices?.[e.device_id];
        const name=dev?.name_by_user||dev?.name||e.entity_id.replace(/^sensor\.|_current_print_state$/g,"");
        const area=this.h.areas?.[dev?.area_id]?.name;
        const suffix=e.entity_id.match(/_current_print_state_(\d+)$/)?.[1];
        const extra=area?" · "+area:suffix?" · #"+suffix:"";
        this.pick.add(new Option(name+extra,key));
      }
      const bridge=[...groups].find(([,items])=>items[0].platform==="printsphere_bridge");
      if(groups.has(previous))this.pick.value=previous;
      else if(bridge)this.pick.value=bridge[0];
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
    if(relay && this.tab!=="cover"){
      const open=document.createElement("button");
      open.textContent="K2 Plus · HA 서버 라이브 카메라";
      open.onclick=()=>this.dispatchEvent(new CustomEvent("hass-more-info",{detail:{entityId:relay},bubbles:true,composed:true}));
      this.grid.append(open);
    }
    const sections=new Map();
    const covers=new Map();
    for(const group of this.groups?.values()||[]){
      for(const e of group){
        if(e.platform!=="printsphere_bridge"||!e.entity_id.startsWith("image."))continue;
        const attr=this.h.states[e.entity_id]?.attributes;
        if(attr?.source_entity && attr.entity_picture)covers.set(attr.source_entity,e.entity_id);
      }
    }
    for(const {entity_id:original} of items){
      const id=covers.get(original)||original;
      if(relay && source.entity_id===id)continue;
      const state=this.h.states[id];
      const title=state?.attributes.friendly_name||id;
      if(!(title+" "+id).toLowerCase().includes(q))continue;
      const domain=id.split(".")[0];
      const media=domain==="image" || (domain==="camera" && /_(thumbnail|cover|cover_image)(_[0-9]+)?$/.test(id))
        ?"cover":domain==="camera"?"camera":null;
      if(this.tab!=="all" && this.tab!==media)continue;
      const label=media==="cover"?"커버 이미지":media==="camera"?"카메라":({number:"설정값",light:"조명",button:"버튼 및 매크로",switch:"스위치",sensor:"센서",binary_sensor:"상태"})[domain]||domain;
      if(!sections.has(label)){
        const heading=document.createElement("h3");heading.textContent=label;
        const section=document.createElement("section");
        this.grid.append(heading,section);sections.set(label,section);
      }
      const row=document.createElement("button");
      row.title=id;row.append(document.createTextNode(title),document.createElement("b"));
      if(media){
        row.className="media";row.dataset.media=media;
        if(media==="camera" && state?.attributes.printsphere_mode==="Moonraker"){
          row.firstChild.textContent=title+" · "+(this.h.states[state.attributes.printsphere_source]?.attributes.friendly_name||"Moonraker");
        }
        if(media==="cover"){
          const preview=document.createElement("img");
          preview.alt="";preview.loading="lazy";preview.className="preview";
          preview.onerror=()=>{preview.hidden=true;row.lastChild.textContent="커버 없음";};
          preview.onload=()=>{preview.hidden=false;row.lastChild.textContent="커버 보기";};
          row.prepend(preview);
        }else{
          const icon=document.createElement("ha-icon");
          icon.setAttribute("icon","mdi:video-outline");row.prepend(icon);
        }
      }
      row.onclick=()=>this.dispatchEvent(new CustomEvent("hass-more-info",{detail:{entityId:id},bubbles:true,composed:true}));
      sections.get(label).append(row);this.rows.set(id,row);this.update(id,row);
    }
    this.info.textContent=this.rows.size+"개 항목 · 선택하면 HA 상세 창에서 확인하거나 조작할 수 있습니다.";
  }
  update(id,row){
    const s=this.h.states[id];
    if(row.lastState===s && row.ready)return;
    row.ready=true;row.lastState=s;row.disabled=!s;
    const preview=row.querySelector("img");
    if(preview){
      let url=s?.attributes.entity_picture;
      if(url && s.attributes.source_entity?.startsWith("camera.") && s.state!=="unavailable")
        url+=(url.includes("?")?"&":"?")+"v="+encodeURIComponent(s.state);
      if(url && preview.getAttribute("src")!==url){preview.hidden=false;preview.src=url;}
      if(!url){preview.hidden=true;preview.removeAttribute("src");}
    }
    row.lastChild.textContent=!s?"연결 대기":
      row.dataset.media==="cover" && preview?.hasAttribute("src")?"커버 보기":this.h.formatEntityState(s);
  }
}
if(!customElements.get("printsphere-panel"))customElements.define("printsphere-panel",PrintSpherePanel);
