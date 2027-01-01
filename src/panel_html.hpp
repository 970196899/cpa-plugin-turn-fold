#pragma once

namespace xctf {
inline constexpr char kPanelHtml[] = R"XCTFPANEL(<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>破除百限</title>
<style>
:root{color-scheme:light;--bg:#f5f6f8;--surface:#fff;--text:#242830;--muted:#67707d;--line:#dce2e8;--accent:#2f6fae;--danger:#b83f48;--warn:#8a6015;--soft:#edf3fa;font:14px/1.6 -apple-system,BlinkMacSystemFont,"Segoe UI","Microsoft YaHei",sans-serif}
[data-theme=dark]{color-scheme:dark;--bg:#15171b;--surface:#1e2228;--text:#eef0f3;--muted:#aeb5c0;--line:#38404b;--accent:#70a7e3;--danger:#f08a91;--warn:#e2bc71;--soft:#263447}*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--text)}main{max-width:1160px;margin:0 auto;padding:32px 24px 60px}header{display:flex;align-items:center;justify-content:space-between;gap:20px;margin-bottom:24px}h1{font-size:25px;letter-spacing:.02em;margin:0}h2{font-size:17px;margin:0 0 14px}p{margin:8px 0}.muted{color:var(--muted)}.actions{display:flex;flex-wrap:wrap;align-items:center;gap:8px}button,input,select{font:inherit}button{cursor:pointer;border:1px solid var(--line);border-radius:7px;padding:8px 14px;background:var(--surface);color:var(--text)}button:hover:not(:disabled){border-color:var(--accent)}button.primary{background:var(--accent);color:var(--surface);border-color:var(--accent)}button.danger{color:var(--danger)}button:disabled{cursor:default;opacity:.5}input[type=password],input[type=number],select{background:var(--surface);color:var(--text);border:1px solid var(--line);border-radius:7px;padding:9px 11px;max-width:100%}input:focus,select:focus,button:focus-visible{outline:2px solid var(--accent);outline-offset:2px}input[type=checkbox]{accent-color:var(--accent)}section{background:var(--surface);border:1px solid var(--line);border-radius:10px;padding:22px;margin-bottom:20px}.message{border-left:3px solid var(--accent);padding:10px 14px;margin-bottom:20px;background:var(--soft);white-space:pre-line}.message.error{border-color:var(--danger);color:var(--danger)}.message:empty{display:none}.recover-bar{display:flex;flex-wrap:wrap;align-items:center;gap:10px;padding:12px 14px;border:1px solid var(--warn);border-radius:8px;margin-bottom:20px;background:var(--soft)}#directory-note{color:var(--warn);white-space:pre-line}.table-wrap{overflow:auto}table{width:100%;border-collapse:collapse;text-align:left}th{color:var(--muted);font-weight:500;font-size:12px}th,td{border-bottom:1px solid var(--line);padding:13px 10px;vertical-align:top}td:first-child,th:first-child{padding-left:0}tbody tr:last-child td{border-bottom:0}td.actions-cell{white-space:nowrap}td.actions-cell button{padding:4px 10px}.provider-name{font-weight:600}.provider-detail{font-size:12px;color:var(--muted);overflow-wrap:anywhere}.tag{display:inline-block;padding:2px 8px;border:1px solid var(--line);border-radius:5px;font-size:12px;margin:0 5px 5px 0;overflow-wrap:anywhere}.tag.auto{border-color:var(--accent);color:var(--accent)}.tag.invalid{color:var(--danger)}.status{font-size:12px;color:var(--muted)}.params{display:flex;flex-wrap:wrap;align-items:end;gap:16px}.field{display:grid;gap:6px}.field input[type=number]{width:160px}.section-head{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:12px}.maintenance{font-size:12px;color:var(--muted);margin-top:18px;border-top:1px solid var(--line);padding-top:14px}#empty,#records-empty{padding:24px 0;text-align:center;color:var(--muted)}#auth{display:flex;flex-wrap:wrap;align-items:end;gap:12px}#auth p{flex-basis:100%;font-size:12px}dialog{width:min(570px,calc(100% - 30px));padding:25px;border:1px solid var(--line);border-radius:12px;background:var(--surface);color:var(--text)}dialog::backdrop{background:#0008}dialog select{width:100%}#model-options{max-height:290px;overflow:auto;border:1px solid var(--line);border-radius:7px;padding:10px 12px;margin:8px 0 14px}#model-options label{display:flex;align-items:start;gap:9px;padding:7px 0}#model-options small{display:block;color:var(--muted)}.dialog-actions{display:flex;justify-content:flex-end;gap:10px;margin-top:20px}#dialog-message{color:var(--danger);white-space:pre-line}.enabled-row{display:flex;align-items:center;gap:8px;margin-top:15px}.login-state{font-size:12px;color:var(--muted)}[hidden]{display:none!important}
</style></head><body><main>
<header><div><h1>破除百限</h1><p class="muted">安装即用：自动折叠超长对话早期历史，触限自动收录站点与模型（保留尾部消息与工具上下文）。 插件版本 v0.10.0。</p></div><div class="actions"><button id="add-rule" class="primary" disabled>添加生效站点</button><button id="refresh-providers" disabled>刷新供应商</button><button id="clear-auth" class="danger">清除口令</button></div></header>
<section id="auth"><label class="field">CPA 管理口令<input id="management-key" type="password" autocomplete="off" spellcheck="false" placeholder="输入当前站点的 CPA 管理口令"></label><button id="connect" class="primary">验证并记忆口令</button><span id="login-state" class="login-state">正在检查浏览器隔离存储...</span><p class="muted">首次手填验证通过后仅保存在本插件当前站点的隔离存储中，不读取也不影响 CPA 主面板登录态。</p></section>
<div id="message" class="message" role="status" aria-live="polite"></div>
<div id="recover-bar" class="recover-bar" hidden><span id="recover-text"></span><button id="btn-save-memory" class="primary">确认保存至磁盘</button><button id="btn-reload-disk">刷新采用磁盘最新状态</button></div>
<section><h2>已配置折叠的供应商</h2><p id="directory-note"></p><div class="table-wrap"><table><thead><tr><th>供应商</th><th>已选模型</th><th>启用 / 运行状态</th><th>操作</th></tr></thead><tbody id="rules"></tbody></table></div><div id="empty">验证口令后查看已配置站点。</div></section>
<section><h2>折叠触发设置</h2><div class="params"><label class="field">触发轮数<input id="trigger-turns" type="number" min="2" step="1" value="95" disabled></label><label class="field">保留轮数<input id="keep-turns" type="number" min="1" step="1" value="40" disabled></label><button id="save-params" class="primary" disabled>保存参数</button><label class="enabled-row"><input id="auto-enroll-toggle" type="checkbox" checked disabled>触发自动收录（触限 400 自动加入并启用）</label></div><p class="muted">默认 95 轮触发、保留 40 轮。关闭自动收录仅停止自动改规则，不影响已有启用站点。</p></section>
<section id="gpt-compat-section"><h2>星驰 gpt 模型兼容改写</h2><label class="enabled-row"><input id="gpt-compat-toggle" type="checkbox" disabled>星驰 gpt 模型兼容改写（即时生效）</label><h3>手动追加站点</h3><p class="muted">「星驰API」开头的站点内置生效。下列名单只追加兼容改写，不会开启折叠；失效项保留原名称和地址，不自动重绑。</p><div id="gpt-manual-sites"></div><div class="actions"><select id="gpt-site-select" aria-label="手动追加站点候选" disabled></select><button id="gpt-site-add" disabled>添加手动站点</button><button id="gpt-site-save" class="primary" disabled>保存手动站点</button></div><p id="gpt-site-note" class="muted"></p><div class="section-head"><h2>身份句替换表</h2><div class="actions"><button id="gpt-add">添加</button><button id="gpt-default">恢复默认</button></div></div><div id="gpt-replacements"></div><button id="gpt-save" class="primary" disabled>保存兼容设置</button></section>
<section><div class="section-head"><h2>触发记录（最近 50 条）</h2><button id="clear-records" disabled>清空记录</button></div><div class="table-wrap"><table><thead><tr><th>站点 / 模型</th><th>入口</th><th>处理状态</th><th>次数</th></tr></thead><tbody id="records"></tbody></table></div><div id="records-empty">暂无触发记录。</div></section>
<dialog id="rule-dialog" aria-labelledby="dialog-title"><h2 id="dialog-title">添加生效站点</h2><label class="field">供应商<select id="provider-select"></select></label><p class="muted">模型多选（实际名称与配置别名）</p><div id="model-options"></div><label class="enabled-row"><input id="rule-enabled" type="checkbox" checked>启用此站点折叠</label><p id="dialog-message" role="alert"></p><div class="dialog-actions"><button id="cancel-rule">取消</button><button id="save-rule" class="primary">保存</button></div></dialog>
)XCTFPANEL"
R"XCTFPANEL(</main><script>
'use strict';
const API='/v0/management/plugins/xingchi-turn-fold';
const DB_NAME='xctf-auth-db';
const STORE='kv';
const $=id=>document.getElementById(id);
const GPT_DEFAULTS=[
  {original:"You are Claude Code, Anthropic's official CLI for Claude.",replacement:"You are Codex, OpenAI's official CLI for coding."},
  {original:"You are a Claude agent, built on Anthropic's Claude Agent SDK.",replacement:"You are a Codex agent, built on OpenAI's Codex agent SDK."},
  {original:"You are an agent for Claude Code, Anthropic's official CLI for Claude.",replacement:"You are an agent for Codex CLI, OpenAI's official coding CLI."}
];

let gptDraftRevision=null;
let gptDraft=[];
let manualDraftRevision=null;
let manualDraft=[];
let manualSaveUnknown=false;
let db=null;
let storageAvailable=false;
let pageAuthEpoch=0;
let memSession=null; // { token, revokeEpoch, pageEpoch } or { token, pageEpoch } in memory-only mode
let state=null;
let busy=false;
let editing=null;

function setMsg(text,isErr){const el=$('message');el.textContent=text||'';el.className='message'+(isErr?' error':'');}
function setLoginState(text){$('login-state').textContent=text||'';}

function normalizeCtrl(raw){
  if(!raw||typeof raw!=='object')return {revoke_epoch:0n,reuse_paused:false,verified_token:''};
  const ep=typeof raw.revoke_epoch==='bigint'?raw.revoke_epoch:(typeof raw.revoke_epoch==='number'?BigInt(raw.revoke_epoch):0n);
  return {revoke_epoch:ep,reuse_paused:Boolean(raw.reuse_paused),verified_token:typeof raw.verified_token==='string'?raw.verified_token:''};
}

function enterMemoryOnlyMode(reason){
  storageAvailable=false;
  db=null;
  memSession=null;
  pageAuthEpoch++;
  setLoginState(reason||'浏览器存储不可用，口令仅保留在本页内存（刷新失效）。');
}

function initStorage(){
  return new Promise(resolve=>{
    if(typeof indexedDB==='undefined'){enterMemoryOnlyMode();resolve(false);return;}
    let req;
    try{req=indexedDB.open(DB_NAME,1);}catch(_){enterMemoryOnlyMode();resolve(false);return;}
    req.onupgradeneeded=()=>{const d=req.result;if(!d.objectStoreNames.contains(STORE))d.createObjectStore(STORE);};
    req.onerror=()=>{enterMemoryOnlyMode();resolve(false);};
    req.onsuccess=()=>{
      const opened=req.result;
      try{
        const tx=opened.transaction(STORE,'readwrite');
        const st=tx.objectStore(STORE);
        const probeVal='probe-'+Date.now();
        st.put(probeVal,'__probe__');
        const g=st.get('__probe__');
        let matched=false;
        g.onsuccess=()=>{matched=(g.result===probeVal);st.delete('__probe__');};
        tx.oncomplete=()=>{
          if(matched){db=opened;storageAvailable=true;setLoginState('同源隔离存储已就绪。');resolve(true);}
          else{opened.close();enterMemoryOnlyMode();resolve(false);}
        };
        tx.onerror=()=>{opened.close();enterMemoryOnlyMode();resolve(false);};
        tx.onabort=()=>{opened.close();enterMemoryOnlyMode();resolve(false);};
      }catch(_){opened.close();enterMemoryOnlyMode();resolve(false);}
    };
  });
}

function buildFetchInit(token,init){
  const headers=Object.assign({'Authorization':'Bearer '+token},init&&init.headers?init.headers:{});
  return Object.assign({method:'GET',cache:'no-store',redirect:'error'},init||{},{headers});
}

async function handleAuthFailure(snapRevokeEpoch,snapPageEpoch){
  if(!storageAvailable||!db){
    if(snapPageEpoch===pageAuthEpoch){memSession=null;pageAuthEpoch++;}
    return;
  }
  return new Promise(resolve=>{
    try{
      const tx=db.transaction(STORE,'readwrite');
      const st=tx.objectStore(STORE);
      let updated=false;
      const g=st.get('ctrl');
      g.onsuccess=()=>{
        const cur=normalizeCtrl(g.result);
        if(cur.revoke_epoch===snapRevokeEpoch){
          updated=true;
          if(snapPageEpoch===pageAuthEpoch){memSession=null;pageAuthEpoch++;}
          st.put({revoke_epoch:cur.revoke_epoch+1n,reuse_paused:true,verified_token:''},'ctrl');
        }else if(snapPageEpoch===pageAuthEpoch){
          memSession=null;
        }
      };
      tx.oncomplete=()=>{if(updated)setLoginState('口令已失效，已自动清除共享记忆，请重新手填验证。');resolve();};
      tx.onerror=()=>{enterMemoryOnlyMode('本页已停发，未能确认清除其他标签页共享口令');resolve();};
      tx.onabort=()=>{enterMemoryOnlyMode('本页已停发，未能确认清除其他标签页共享口令');resolve();};
    }catch(_){enterMemoryOnlyMode('本页已停发，未能确认清除其他标签页共享口令');resolve();}
  });
}

// 普通接口请求：在单次 IndexedDB readwrite 事务 get('ctrl').onsuccess 同步帧内取值校验并立即发起 fetch（消除 TOCTOU）
function dispatchStoredAuthFetch(url,init){
  if(!storageAvailable||!db){
    const snapPage=pageAuthEpoch;
    if(!memSession||!memSession.token||memSession.pageEpoch!==snapPage)return Promise.resolve({aborted:true,reason:'no_token'});
    const p=fetch(url,buildFetchInit(memSession.token,init));
    return p.then(async res=>{
      if(res.status===401||res.status===403){await handleAuthFailure(0n,snapPage);return {aborted:true,status:res.status};}
      if(snapPage!==pageAuthEpoch)return {aborted:true,stale:true};
      return {ok:res.ok,status:res.status,res};
    });
  }
  return new Promise(resolve=>{
    const intentPage=pageAuthEpoch;
    let fetchPromise=null;
    let snap=null;
    let ctrlAbort=new AbortController();
    let tx;
    try{tx=db.transaction(STORE,'readwrite');}catch(_){enterMemoryOnlyMode();resolve({aborted:true,reason:'idb_err'});return;}
    const g=tx.objectStore(STORE).get('ctrl');
    g.onsuccess=()=>{
      if(intentPage!==pageAuthEpoch)return;
      const cur=normalizeCtrl(g.result);
      if(cur.reuse_paused)return;
      let tok=cur.verified_token;
      if(!tok&&memSession&&memSession.token&&memSession.revokeEpoch===cur.revoke_epoch&&memSession.pageEpoch===pageAuthEpoch){
        tok=memSession.token;
      }
      if(!tok)return;
      snap={revoke_epoch:cur.revoke_epoch,page_epoch:pageAuthEpoch};
      const merged=buildFetchInit(tok,Object.assign({},init||{},{signal:ctrlAbort.signal}));
      fetchPromise=fetch(url,merged);
    };
    tx.oncomplete=()=>{
      if(!fetchPromise||!snap){resolve({aborted:true,reason:'no_token'});return;}
      fetchPromise.then(async res=>{
        if(res.status===401||res.status===403){
          await handleAuthFailure(snap.revoke_epoch,snap.page_epoch);
          resolve({aborted:true,status:res.status});
          return;
        }
        if(snap.page_epoch!==pageAuthEpoch){resolve({aborted:true,stale:true});return;}
        resolve({ok:res.ok,status:res.status,res,snap});
      }).catch(err=>resolve({aborted:true,error:String(err)}));
    };
    tx.onabort=()=>{try{ctrlAbort.abort();}catch(_){}resolve({aborted:true,reason:'tx_abort'});};
    tx.onerror=()=>{try{ctrlAbort.abort();}catch(_){}resolve({aborted:true,reason:'tx_error'});};
  });
}

// 显式手填验证：允许在 reuse_paused 下执行，成功 200 在新短 readwrite 事务核对双代次并原子推进 E+1n
function verifyAndConnect(inputKey){
  const key=(inputKey||'').trim();
  if(!key){setMsg('请输入当前站点的 CPA 管理口令。',true);return Promise.resolve(false);}
  const startPageEpoch=++pageAuthEpoch;
  if(!storageAvailable||!db){
    return fetch(API+'/state',buildFetchInit(key)).then(async res=>{
      if(startPageEpoch!==pageAuthEpoch)return false;
      if(res.status===401||res.status===403){setMsg('管理口令无效（'+res.status+'）。',true);return false;}
      if(!res.ok){setMsg('连接失败（HTTP '+res.status+'）。',true);return false;}
      const data=await res.json();
      if(startPageEpoch!==pageAuthEpoch)return false;
      memSession={token:key,pageEpoch:startPageEpoch};
      $('management-key').value='';
      setLoginState('已验证（仅本页内存有效）。');
      await onStateLoaded(data);
      return true;
    }).catch(e=>{setMsg('连接异常：'+e,true);return false;});
  }
  return new Promise(resolve=>{
    let fetchPromise=null;
    let startRevokeEpoch=0n;
    let tx;
    try{tx=db.transaction(STORE,'readwrite');}catch(_){enterMemoryOnlyMode();resolve(false);return;}
    const g=tx.objectStore(STORE).get('ctrl');
    g.onsuccess=()=>{
      if(startPageEpoch!==pageAuthEpoch)return;
      const cur=normalizeCtrl(g.result);
      startRevokeEpoch=cur.revoke_epoch;
      fetchPromise=fetch(API+'/state',buildFetchInit(key));
    };
    tx.oncomplete=()=>{
      if(!fetchPromise){resolve(false);return;}
      fetchPromise.then(async res=>{
        if(res.status===401||res.status===403){
          await handleAuthFailure(startRevokeEpoch,startPageEpoch);
          setMsg('管理口令无效（'+res.status+'）。',true);
          resolve(false);
          return;
        }
        if(!res.ok){setMsg('连接失败（HTTP '+res.status+'）。',true);resolve(false);return;}
        const data=await res.json();
        if(startPageEpoch!==pageAuthEpoch){resolve(false);return;}
        const committed=await new Promise(res2=>{
          try{
            const wtx=db.transaction(STORE,'readwrite');
            const st=wtx.objectStore(STORE);
            let nextEpoch=0n;
            let didWrite=false;
            const wg=st.get('ctrl');
            wg.onsuccess=()=>{
              const cur=normalizeCtrl(wg.result);
              if(cur.revoke_epoch===startRevokeEpoch&&pageAuthEpoch===startPageEpoch){
                nextEpoch=cur.revoke_epoch+1n;
                didWrite=true;
                st.put({revoke_epoch:nextEpoch,reuse_paused:false,verified_token:key},'ctrl');
              }
            };
            wtx.oncomplete=()=>{
              if(didWrite&&pageAuthEpoch===startPageEpoch){
                memSession={token:key,revokeEpoch:nextEpoch,pageEpoch:startPageEpoch};
                res2(true);
              }else res2(false);
            };
            wtx.onerror=()=>res2(false);
            wtx.onabort=()=>res2(false);
          }catch(_){res2(false);}
        });
        if(!committed){resolve(false);return;}
        $('management-key').value='';
        setLoginState('口令已验证并记忆在当前站点隔离存储中（刷新免重输）。');
        await onStateLoaded(data);
        resolve(true);
      }).catch(e=>{setMsg('连接异常：'+e,true);resolve(false);});
    };
    tx.onerror=()=>resolve(false);
    tx.onabort=()=>resolve(false);
  });
}

function clearAuth(){
  pageAuthEpoch++;
  memSession=null;
  state=null;
  render();
  if(!storageAvailable||!db){setLoginState('已清除本页口令。');setMsg('已清除口令。',false);return Promise.resolve();}
  return new Promise(resolve=>{
    try{
      const tx=db.transaction(STORE,'readwrite');
      const st=tx.objectStore(STORE);
      const g=st.get('ctrl');
      g.onsuccess=()=>{
        const cur=normalizeCtrl(g.result);
        st.put({revoke_epoch:cur.revoke_epoch+1n,reuse_paused:true,verified_token:''},'ctrl');
      };
      tx.oncomplete=()=>{setLoginState('已清除口令（同源其他标签页同步停发，不影响主面板）。');setMsg('已清除口令。',false);resolve();};
      tx.onerror=()=>{enterMemoryOnlyMode('本页已停发，未能确认清除其他标签页共享口令');resolve();};
      tx.onabort=()=>{enterMemoryOnlyMode('本页已停发，未能确认清除其他标签页共享口令');resolve();};
    }catch(_){enterMemoryOnlyMode('本页已停发，未能确认清除其他标签页共享口令');resolve();}
  });
}

async function apiJson(method,subpath,bodyObj){
  const init={method};
  if(bodyObj!==undefined){init.headers={'Content-Type':'application/json'};init.body=JSON.stringify(bodyObj);}
  if(method==='PUT'&&subpath==='/gpt-compat'&&bodyObj&&Object.prototype.hasOwnProperty.call(bodyObj,'gpt_compat_sites'))
    return manualSitesRequest(init);
  const r=await dispatchStoredAuthFetch(API+subpath,init);
  if(r.aborted){
    if(r.status===401||r.status===403)setMsg('口令已失效，请重新验证。',true);
    return null;
  }
  const data=await r.res.json().catch(()=>({}));
  if(r.status===409){
    if(data&&data.ui_revision)state=data;
    render();
    setMsg('页面状态已过期或存在磁盘冲突（409），已刷新最新状态，请确认后重试。',true);
    return null;
  }
  if(!r.ok){setMsg((data&&data.error)||('请求失败：HTTP '+r.status),true);return null;}
  return data;
}

async function tryBrowserCatalogFallback(s){
  if(!s||!s.needs_browser_catalog_fallback||s.directory_status==='non_file_mode')return;
  const snapEpoch=s.catalog_epoch;
  const y=await dispatchStoredAuthFetch('/v8/management/config.yaml',{method:'GET'});
  if(y.aborted||!y.ok)return;
  const yamlText=await y.res.text();
  const synced=await apiJson('POST','/catalog-sync',{catalog_epoch:snapEpoch,config_yaml:yamlText});
  if(synced){state=synced;render();}
}

async function onStateLoaded(data){
  state=data;
  resetManualDraftFromState();
  render();
  if(state&&state.needs_browser_catalog_fallback&&state.directory_status!=='non_file_mode'){
    await tryBrowserCatalogFallback(state);
  }
}

async function loadState(){
  const data=await apiJson('GET','/state');
  if(data)await onStateLoaded(data);
}

)XCTFPANEL"
R"XCTFPANEL(function resetManualDraftFromState(){
  manualDraft=(state&&Array.isArray(state.gpt_compat_sites)?state.gpt_compat_sites:[]).map(x=>Object.assign({},x));
  manualDraftRevision=state?state.ui_revision:null;
  manualSaveUnknown=false;
}
function completeManualState(data){
  return data&&typeof data.ui_revision==='string'&&Array.isArray(data.providers)&&Array.isArray(data.gpt_compat_sites);
}
async function manualSitesRequest(init){
  const epoch=pageAuthEpoch;
  let r;
  try{r=await dispatchStoredAuthFetch(API+'/gpt-compat',init);}catch(_){r={aborted:true,error:true};}
  if(epoch!==pageAuthEpoch||(r.aborted&&(r.stale||r.status===401||r.status===403||r.reason==='no_token'))){
    manualDraft=[];manualDraftRevision=state?state.ui_revision:null;manualSaveUnknown=true;render();
    setMsg('登录状态已变化，手动名单保存结果未确认，请重新验证并读取。',true);return null;
  }
  if(!r.aborted){
    const data=await r.res.json().catch(()=>null);
    if(epoch!==pageAuthEpoch)return null;
    if(completeManualState(data)){
      state=data;resetManualDraftFromState();render();
      if(!r.ok){
        const detail=data.handover_unconfirmed?(data.save_warning||'已落盘，交接尚未确认，请确认恢复状态。'):
          data.disk_conflict?'磁盘状态冲突，已暂停手动改写，请确认采用磁盘状态。':
          data.error||data.save_warning||('请求失败：HTTP '+r.status);
        setMsg(detail,true);return null;
      }
      return data;
    }
  }
  // 保存可能已完成；仅复读一次，不自动重发 PUT。
  try{
    const read=await dispatchStoredAuthFetch(API+'/state',{method:'GET'});
    if(epoch!==pageAuthEpoch)return null;
    if(!read.aborted&&read.ok){
      const current=await read.res.json().catch(()=>null);
      if(epoch!==pageAuthEpoch)return null;
      if(completeManualState(current)){
        state=current;resetManualDraftFromState();render();
        setMsg('未收到完整保存结果，已重新读取服务器名单，请核对后操作。',true);return null;
      }
    }
  }catch(_){}
  if(epoch===pageAuthEpoch){manualSaveUnknown=true;render();setMsg('保存结果未知，请刷新重新读取；旧草稿已禁止提交。',true);}
  return null;
}
function renderManualSites(){
  const providers=state&&Array.isArray(state.providers)?state.providers:[];
  const selected=new Set(manualDraft.map(x=>x.provider_key));
  const catalogReady=Boolean(state&&state.gpt_compat_catalog_ready);
  const box=$('gpt-manual-sites');box.textContent='';
  for(const item of manualDraft){
    const provider=providers.find(p=>p.provider_key===item.provider_key);
    const available=catalogReady&&provider&&provider.gpt_compat_selectable;
    const saved=state&&Array.isArray(state.gpt_compat_sites)&&state.gpt_compat_sites.find(x=>x.provider_key===item.provider_key);
    const row=document.createElement('div');row.className='params';row.style.margin='10px 0';
    const label=document.createElement('span');
    label.textContent=(item.provider_name||'未命名站点')+' — '+(item.base_url||'')+
      (provider&&provider.prefix?' · 前缀：'+provider.prefix:'')+' · '+(!available?'失效':saved?'有效':'待保存');
    const remove=document.createElement('button');remove.textContent='移除手动站点';remove.className='danger';
    remove.disabled=!state||busy||manualSaveUnknown;
    remove.onclick=()=>{manualDraft=manualDraft.filter(x=>x.provider_key!==item.provider_key);renderManualSites();};
    row.append(label,remove);box.appendChild(row);
  }
  const select=$('gpt-site-select');select.textContent='';
  for(const provider of providers.filter(p=>catalogReady&&p.gpt_compat_selectable&&!selected.has(p.provider_key))){
    const option=document.createElement('option');option.value=provider.provider_key;
    option.textContent=(provider.provider_name||'未命名站点')+' — '+provider.base_url+
      (provider.prefix?' · 前缀：'+provider.prefix:'');select.appendChild(option);
  }
  select.disabled=!state||busy||manualSaveUnknown||!select.options.length;
  $('gpt-site-add').disabled=select.disabled;
  $('gpt-site-save').disabled=!state||busy||manualSaveUnknown;
  $('gpt-site-note').textContent=!state?'验证口令后管理手动名单。':manualSaveUnknown?'结果未知，请刷新重新读取。':
    !catalogReady?'当前目录未就绪或存在磁盘冲突，不能新增站点；已保存的失效项可保留或移除。':
    '添加或移除后点击「保存手动站点」，下一次请求生效。';
}
async function saveManualSites(){
  if(!state||busy||manualSaveUnknown)return;
  const update={ui_revision:state.ui_revision,gpt_compat_sites:manualDraft.map(x=>x.provider_key)};
  busy=true;render();
  try{
    const data=await apiJson('PUT','/gpt-compat',update);
    if(data){await onStateLoaded(data);setMsg('手动站点名单已保存。',false);}
  }finally{busy=false;render();}
}
)XCTFPANEL"
R"XCTFPANEL(function resetGptDraftFromState(){
  gptDraft=(state&&Array.isArray(state.gpt_identity_replacements)?state.gpt_identity_replacements:GPT_DEFAULTS)
    .map(x=>({original:String(x.original??''),replacement:String(x.replacement??'')}));
  gptDraftRevision=state?state.ui_revision:null;
}

function renderGptReplacements(){
  const box=$('gpt-replacements');
  box.textContent='';
  gptDraft.forEach((item,index)=>{
    const row=document.createElement('div');row.className='params';row.style.margin='10px 0';
    const original=document.createElement('input');original.type='text';original.value=item.original;original.setAttribute('aria-label','原句');
    original.oninput=()=>{gptDraft[index].original=original.value;};
    const replacement=document.createElement('input');replacement.type='text';replacement.value=item.replacement;replacement.setAttribute('aria-label','替换成');
    replacement.oninput=()=>{gptDraft[index].replacement=replacement.value;};
    const originalLabel=document.createElement('label');originalLabel.className='field';originalLabel.textContent='原句';originalLabel.appendChild(original);
    const replacementLabel=document.createElement('label');replacementLabel.className='field';replacementLabel.textContent='替换成';replacementLabel.appendChild(replacement);
    const remove=document.createElement('button');remove.className='danger';remove.textContent='删除该句';remove.disabled=busy;
    remove.onclick=()=>{gptDraft.splice(index,1);renderGptReplacements();};
    row.append(originalLabel,replacementLabel,remove);box.appendChild(row);
  });
}

async function saveGptReplacements(){
  if(!state)return;
  const seen=new Set();
  for(const item of gptDraft){
    if(!item.original.trim()){setMsg('身份原句不能为空。',true);return;}
    if(seen.has(item.original)){setMsg('身份原句不能重复。',true);return;}
    seen.add(item.original);
  }
  busy=true;render();
  const data=await apiJson('PUT','/gpt-compat',{ui_revision:state.ui_revision,gpt_identity_replacements:gptDraft});
  busy=false;
  if(data){await onStateLoaded(data);setMsg('身份句替换表已保存。',false);}
  else{gptDraftRevision=null;render();}
}

async function setGptCompat(enabled){
  if(!state)return;
  const previous=Boolean(state.gpt_client_compat);
  busy=true;render();
  const data=await apiJson('PUT','/gpt-compat',{ui_revision:state.ui_revision,gpt_client_compat:Boolean(enabled)});
  busy=false;
  if(data){await onStateLoaded(data);setMsg('星驰 gpt 模型兼容改写设置已保存。',false);}
  else{$('gpt-compat-toggle').checked=Boolean(state&&state.gpt_client_compat!==undefined?state.gpt_client_compat:previous);render();}
}

function render(){
  if(!state){manualDraft=[];manualDraftRevision=null;manualSaveUnknown=false;}
  else if(manualDraftRevision!==state.ui_revision)resetManualDraftFromState();
  if(state&&gptDraftRevision!==state.ui_revision)resetGptDraftFromState();
)XCTFPANEL"
R"XCTFPANEL(  const connected=Boolean(state);
  $('add-rule').disabled=!connected||busy;
  $('refresh-providers').disabled=!connected||busy;
  $('trigger-turns').disabled=!connected||busy;
  $('keep-turns').disabled=!connected||busy;
  $('save-params').disabled=!connected||busy;
  $('auto-enroll-toggle').disabled=!connected||busy;
  $('gpt-compat-toggle').disabled=!connected||busy;
  $('gpt-add').disabled=!connected||busy;
  $('gpt-default').disabled=!connected||busy;
  $('gpt-save').disabled=!connected||busy;
  $('clear-records').disabled=!connected||busy;
  $('gpt-compat-toggle').checked=Boolean(connected&&state.gpt_client_compat!==false);

  const rbar=$('recover-bar');
  if(connected&&(state.write_failed||state.handover_unconfirmed||state.disk_conflict)){
    rbar.hidden=false;
    $('recover-text').textContent=state.save_warning||'存在未落盘或磁盘冲突状态，请确认处理。';
    $('btn-save-memory').hidden=Boolean(state.disk_conflict);
  }else{
    rbar.hidden=true;
  }

  $('directory-note').textContent=connected?(state.directory_message||''):'';
  const tbody=$('rules');
  tbody.innerHTML='';
  const rules=connected&&Array.isArray(state.rules)?state.rules:[];
  $('empty').hidden=!connected||rules.length>0;
  for(const rule of rules){
    const tr=document.createElement('tr');
    const tdProv=document.createElement('td');
    const pn=document.createElement('div');pn.className='provider-name';
    pn.textContent=rule.provider_name||(rule.pending_provider?'待选择供应商':'未知供应商');
    tdProv.appendChild(pn);
    if(rule.base_url){const pd=document.createElement('div');pd.className='provider-detail';pd.textContent=rule.base_url;tdProv.appendChild(pd);}
    if(rule.auto_enrolled){const b=document.createElement('span');b.className='tag auto';b.textContent='自动收录';tdProv.appendChild(b);}
    tr.appendChild(tdProv);

    const tdModels=document.createElement('td');
    const models=Array.isArray(rule.models)?rule.models:[];
    if(models.length===0){const t=document.createElement('span');t.className='tag invalid';t.textContent='待选择模型';tdModels.appendChild(t);}
    for(const m of models){const t=document.createElement('span');t.className='tag';t.textContent=m;tdModels.appendChild(t);}
    tr.appendChild(tdModels);

    const tdStat=document.createElement('td');
    const chk=document.createElement('input');chk.type='checkbox';chk.checked=Boolean(rule.enabled);chk.disabled=busy;
    chk.onchange=()=>toggleRule(rule,chk.checked);
    tdStat.appendChild(chk);
    const st=document.createElement('span');st.className='status';
    let label=rule.enabled?'已启用':'已停用';
    if(rule.status==='provider_invalid')label='供应商已失效';
    else if(rule.status==='model_invalid')label='模型已失效';
    else if(rule.pending_provider)label='待选择供应商';
    st.textContent=' '+label;
    tdStat.appendChild(st);
    tr.appendChild(tdStat);

    const tdAct=document.createElement('td');tdAct.className='actions-cell';
    const bEdit=document.createElement('button');bEdit.textContent='修改模型';bEdit.onclick=()=>openDialog(rule);
    const bDel=document.createElement('button');bDel.className='danger';bDel.textContent='删除';bDel.onclick=()=>deleteRule(rule.id);
    tdAct.appendChild(bEdit);tdAct.appendChild(document.createTextNode(' '));tdAct.appendChild(bDel);
    tr.appendChild(tdAct);
    tbody.appendChild(tr);
  }

  if(connected&&state.params){
    $('trigger-turns').value=state.params.trigger_turns||95;
    $('keep-turns').value=state.params.keep_turns||40;
    $('auto-enroll-toggle').checked=Boolean(state.auto_enroll_enabled);
  }

  const rbody=$('records');
  rbody.innerHTML='';
  const recs=connected&&Array.isArray(state.records)?state.records:[];
  $('records-empty').hidden=recs.length>0;
  for(const rec of recs){
    const tr=document.createElement('tr');
    const c1=document.createElement('td');c1.textContent=(rec.provider_name||'未归属站点')+' / '+(rec.model||'-');
    const c2=document.createElement('td');c2.textContent=rec.entry_path||'-';
    const c3=document.createElement('td');c3.textContent=rec.status_label||'';
    const c4=document.createElement('td');c4.textContent=String(rec.count||1);
    tr.appendChild(c1);tr.appendChild(c2);tr.appendChild(c3);tr.appendChild(c4);
    rbody.appendChild(tr);
  }
  renderGptReplacements();
  renderManualSites();
}

function openDialog(rule){
  editing=rule||null;
  $('dialog-title').textContent=editing?'修改生效模型':'添加生效站点';
  $('dialog-message').textContent='';
  const sel=$('provider-select');
  sel.innerHTML='';
  const providers=(state&&Array.isArray(state.providers))?state.providers:[];
  for(const p of providers){
    const opt=document.createElement('option');
    opt.value=p.provider_key;
    opt.textContent=(p.provider_name||p.provider_type)+(p.base_url?' ('+p.base_url+')':'');
    if(editing&&editing.provider_key===p.provider_key)opt.selected=true;
    sel.appendChild(opt);
  }
  $('rule-enabled').checked=editing?Boolean(editing.enabled):true;
  renderModelOptions();
  $('rule-dialog').showModal();
}

function renderModelOptions(){
  const box=$('model-options');
  box.innerHTML='';
  const pkey=$('provider-select').value;
  const prov=(state&&state.providers||[]).find(p=>p.provider_key===pkey);
  const chosen=new Set(editing&&editing.provider_key===pkey&&Array.isArray(editing.models)?editing.models:[]);
  const models=prov&&Array.isArray(prov.models)?prov.models:[];
  const shown=new Set();
  const append=(name,aliases)=>{
    if(shown.has(name))return;
    shown.add(name);
    const lbl=document.createElement('label');
    const cb=document.createElement('input');cb.type='checkbox';cb.value=name;cb.checked=chosen.has(name);
    lbl.appendChild(cb);
    const sp=document.createElement('span');sp.textContent=name;
    if(aliases&&aliases.length){const sm=document.createElement('small');sm.textContent='别名: '+aliases.join(', ');sp.appendChild(sm);}
    lbl.appendChild(sp);box.appendChild(lbl);
  };
  for(const m of models){
    const name=typeof m==='string'?m:m.name;
    append(name,m.aliases||[]);
  }
  if(editing&&editing.provider_key===pkey&&Array.isArray(editing.fallback_models))
    for(const name of editing.fallback_models)append(name,[]);
}

async function saveDialog(){
  const pkey=$('provider-select').value;
  const models=[...$('model-options').querySelectorAll('input:checked')].map(x=>x.value);
  const enabled=$('rule-enabled').checked;
  const rule={id:editing?editing.id:'',provider_key:pkey,models,enabled};
  const data=await apiJson(editing?'PUT':'POST','/rules',{ui_revision:state.ui_revision,rule});
  if(data){$('rule-dialog').close();await onStateLoaded(data);setMsg('已保存站点配置。',false);}
}

async function toggleRule(rule,enabled){
  const data=await apiJson('PUT','/rules',{ui_revision:state.ui_revision,rule:Object.assign({},rule,{enabled})});
  if(data)await onStateLoaded(data);
}

async function deleteRule(id){
  const data=await apiJson('DELETE','/rules',{ui_revision:state.ui_revision,id});
  if(data){await onStateLoaded(data);setMsg('已删除规则。',false);}
}

$('connect').onclick=()=>verifyAndConnect($('management-key').value);
$('clear-auth').onclick=()=>clearAuth();
$('add-rule').onclick=()=>openDialog(null);
$('cancel-rule').onclick=()=>$('rule-dialog').close();
$('save-rule').onclick=()=>saveDialog();
$('provider-select').onchange=()=>renderModelOptions();
$('refresh-providers').onclick=async()=>{const d=await apiJson('POST','/refresh');if(d){await onStateLoaded(d);setMsg('已刷新供应商目录。',false);}};
$('save-params').onclick=async()=>{
  const d=await apiJson('PUT','/params',{ui_revision:state.ui_revision,trigger_turns:Number($('trigger-turns').value),keep_turns:Number($('keep-turns').value)});
  if(d){await onStateLoaded(d);setMsg('折叠触发设置已保存。',false);}
};
$('auto-enroll-toggle').onchange=async()=>{
  const d=await apiJson('PUT','/settings',{ui_revision:state.ui_revision,auto_enroll_enabled:$('auto-enroll-toggle').checked});
  if(d){await onStateLoaded(d);setMsg('自动收录开关已更新。',false);}
};
$('gpt-compat-toggle').onchange=()=>setGptCompat($('gpt-compat-toggle').checked);
$('gpt-add').onclick=()=>{gptDraft.push({original:'',replacement:''});renderGptReplacements();};
$('gpt-default').onclick=()=>{gptDraft=GPT_DEFAULTS.map(x=>({original:x.original,replacement:x.replacement}));renderGptReplacements();};
$('gpt-save').onclick=()=>saveGptReplacements();
$('gpt-site-add').onclick=()=>{
  if(!state||busy||manualSaveUnknown||!state.gpt_compat_catalog_ready)return;
  const provider=(state.providers||[]).find(p=>p.provider_key===$('gpt-site-select').value&&p.gpt_compat_selectable);
  if(provider&&!manualDraft.some(x=>x.provider_key===provider.provider_key)){
    manualDraft.push({provider_key:provider.provider_key,provider_name:provider.provider_name,base_url:provider.base_url});renderManualSites();
  }
};
$('gpt-site-save').onclick=()=>saveManualSites();
$('clear-records').onclick=async()=>{
  const d=await apiJson('POST','/records/clear',{ui_revision:state.ui_revision});
  if(d){await onStateLoaded(d);setMsg('触发记录已清空。',false);}
};
$('btn-save-memory').onclick=async()=>{
  const d=await apiJson('POST','/state/confirm-recover',{ui_revision:state.ui_revision,action:'save_memory'});
  if(d){await onStateLoaded(d);setMsg('已确认保存至磁盘。',false);}
};
$('btn-reload-disk').onclick=async()=>{
  const d=await apiJson('POST','/state/confirm-recover',{ui_revision:state.ui_revision,action:'reload_disk'});
  if(d){await onStateLoaded(d);setMsg('已刷新采用磁盘最新状态。',false);}
};

(async()=>{
  await initStorage();
  if(storageAvailable)await loadState();
  render();
})();
</script></body></html>)XCTFPANEL";
} // namespace xctf
