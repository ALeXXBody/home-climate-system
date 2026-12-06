#!/usr/bin/env python3
"""Generate the device web UI blob served by the firmware.

Source of truth: ../harness/hcs-mock.html in the roomcard-designer tree
(the approved v2 mock — a stylesheet to copy, never a picture to imitate).
This script assembles the page (mock CSS/markup/UI logic + the real
transport), minifies it safely, gzips it and writes
firmware/include/www_index_gz.h — the firmware serves it PROGMEM with
`Content-Encoding: gzip` (the old plain-text blob was +25 KB; gzip keeps
the esp32_d1_mini stock-slot budget comfortable).

Run from anywhere:  python3 scripts/gen_web_ui.py
"""
import gzip
import pathlib
import re

HERE = pathlib.Path(__file__).resolve().parent
MOCK = HERE.parent.parent / "roomcard-designer" / "harness" / "hcs-mock.html"
OUT = HERE.parent / "firmware" / "include" / "www_index_gz.h"

mock = MOCK.read_text()
css = mock[mock.index("<style>") + 7 : mock.index("</style>")]
body = mock[mock.index('<div id="login_overlay"') : mock.index("<footer>")]
foot = ("<footer>Home Climate System &middot; MIT &middot; "
        '<a href=/api/status target=_blank>API</a></footer>')
js = mock[mock.index("<script>") + 8 : mock.rindex("</script>")]

# ── strip mock-only pieces (transport stubs; the real ones live below) ──
m = re.search(r"const MOCK = \{[\s\S]*?\nlet _ctl = \{\};\n", js)
assert m, "mock data block"
js = js[: m.start()] + js[m.end():]
m = re.search(r"\(function seed\(\)\{[\s\S]*?\}\)\(\);\n", js)
assert m, "mock seed"
js = js[: m.start()] + js[m.end():]

STUB_PAIRS = [
("""async function otLogClear(){ $('otlog').textContent='(cleared)'; }
async function logClear(){ $('syslog').textContent='(cleared)'; }""",
"""async function otLogClear(){try{await fetch('/api/otlog?clear')}catch(e){} otLog()}
async function logClear(){try{await fetch('/api/log?clear=1')}catch(e){} sysLog()}"""),
("""async function doLogin(){ hideLogin(); }
async function doLogout(){ }""",
"""async function doLogin(){
 const r=await fetch('/api/login',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({password:login_pass.value})});
 const j=await r.json().catch(()=>({}));
 if(r.ok){hideLogin();location.reload();}
 else login_err.textContent=j.error||'Login failed';
}
async function doLogout(){await fetch('/api/logout',{method:'POST'});location.reload();}"""),
("""async function setPass(){
 const p=s_otapass.value;
 if(!p||p.length<4){$('msg').textContent='Password must be at least 4 characters';$('msg').style.display='block';return;}
 $('msg').textContent='Password set.';$('msg').style.display='block';s_otapass.value='';loadSettings();
}""",
"""async function setPass(){
 const p=s_otapass.value;
 if(!p||p.length<4){$('msg').textContent='Password must be at least 4 characters';$('msg').style.display='block';return;}
 try{const r=await fetch('/api/auth',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({password:p})});
  if(r.status===401){showLogin();return;}
  const j=await r.json().catch(()=>({}));
  $('msg').textContent=j.ok?'Password set.':'Error: '+(j.error||'failed');
  $('msg').style.display='block';s_otapass.value='';loadSettings();
 }catch(e){$('msg').textContent='Error: '+e;$('msg').style.display='block';}
}"""),
("""async function toggleAuth(){
 const want=s_auth.checked;
 const m=$('msg');m.style.display='block';
 m.textContent=want?'Authentication enabled.':'Authentication disabled — password no longer required.';
 loadSettings();
}""",
"""async function toggleAuth(){
 const want=s_auth.checked;
 try{const r=await fetch('/api/auth',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({enabled:want})});
  if(r.status===401){showLogin();s_auth.checked=!want;return;}
  const j=await r.json().catch(()=>({}));
  const m=$('msg');m.style.display='block';
  m.textContent=j.ok?(want?'Authentication enabled.':'Authentication disabled — password no longer required.'):('Error: '+(j.error||'failed'));
  loadSettings();
 }catch(e){$('msg').textContent='Error: '+e;$('msg').style.display='block';s_auth.checked=!want;}
}"""),
("""async function saveSettings(){
 const m=$('msg');m.style.display='block';m.textContent='Saved. Rebooting…';
}""",
"""async function saveSettings(){
 const b={device_name:s_name.value,mqtt_host:s_host.value,mqtt_port:+s_port.value,
 mqtt_user:s_user.value,mqtt_prefix:s_prefix.value||'hcs'};
 if(s_pass.value)b.mqtt_pass=s_pass.value;
 try{await jpost('/api/settings',b);}catch(e){}
 const m=$('msg');m.style.display='block';m.textContent='Saved. Rebooting…';
 setTimeout(()=>location.reload(),9000);
}"""),
("""async function senTest(){
 try{const r=await jpost('/api/sensors/test',{});
  if(r&&r.ok===false)alert(r.error||'test failed');
  loadSensors();
 }catch(e){alert('test failed');}
}""",
"""async function senTest(){
 try{
  const r=await jpost('/api/sensors/test',{});
  if(r&&r.ok===false){alert(r.error||'test failed');return;}
  const b=$('sen_test_note');if(b)b.textContent='Test running — results appear below in ~1 s.';
  setTimeout(loadSensors,1800);
 }catch(e){alert('test failed');}
}"""),
("""function setGwMode(m){if(!confirm('Switch gateway mode to '+m+'?\\nDevice will save and reboot.'))return;
 alert('Saved. Rebooting…')}""",
"""function setGwMode(m){if(!confirm('Switch gateway mode to '+m+'?\\nDevice will save and reboot.'))return;
 jpost('/api/gw/mode',{mode:m}).then(()=>{alert('Saved. Rebooting…');setTimeout(()=>location.reload(),4000)})}"""),
("""async function otaFromUrl(){const u=ourl.value.trim();if(!u)return;
 if(!confirm('Flash firmware from\\n'+u+'\\n\\nDevice will download and reboot.'))return;
 alert('Update started.');}
async function doReboot(){if(confirm('Reboot device?')){ }}""",
"""async function otaFromUrl(){const u=ourl.value.trim();if(!u)return;
 if(!confirm('Flash firmware from\\n'+u+'\\n\\nDevice will download and reboot.'))return;
 await jpost('/api/ota',{url:u});alert('Update started.');}
async function doReboot(){if(confirm('Reboot device?')){await jpost('/api/reboot');}}"""),
]
for k, v in STUB_PAIRS:
    assert k in js, k[:60]
    js = js.replace(k, v, 1)

REAL_HEAD = """const $=id=>document.getElementById(id);
async function jget(u){const r=await fetch(u);if(r.status===401){showLogin();throw 401}if(!r.ok)throw r.status;return r.json()}
async function jpost(u,b){const r=await fetch(u,{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(b||{})});if(r.status===401){showLogin();throw 401}try{return await r.json()}catch(e){return{ok:r.ok}}}
function showLogin(){login_err.textContent='';login_overlay.style.display='flex';login_pass.focus()}
function hideLogin(){login_overlay.style.display='none';login_pass.value=''}
function yn(v){return v?'ON':'OFF'}
function esc(s){return String(s==null?'':s).replace(/&/g,"&amp;").replace(/</g,"&lt;").replace(/>/g,"&gt;").replace(/"/g,"&quot;")}
const live=[];const ops=[];
let api_fail=0;
"""
m2 = re.search(r"const \$=id=>[\s\S]*?let last=null;", js)
assert m2, "head"
js = js.replace(m2.group(0), "let last=null;", 1)
js = re.sub(r"function esc\(s\)\{[^}]*\}\n", "", js, count=1)
js = js.replace("let last=null;", REAL_HEAD + "let last=null;", 1)
js = re.sub(r"const ops=\[\];[^\n]*\n", "", js, count=1)

body = body.replace(
    '  <button class=a onclick="senTest()">Test sensors</button>',
    '  <button class=a onclick="senTest()">Test sensors</button>\n'
    '  <span class="sub" id="sen_test_note" style="display:inline;margin-left:6px"></span>')

page = ('<!DOCTYPE html>\n<html><head><meta charset="utf-8">\n'
        '<meta name=viewport content="width=device-width,initial-scale=1">\n'
        '<title>Home Climate</title>\n<style>\n' + css + '</style></head><body>\n'
        + body + foot + '\n<script>\n' + js + '\n</script></body></html>')

# ── safe minify: HTML comments, CSS comments, blank lines, indentation ──
page = re.sub(r"<!--[\s\S]*?-->\n?", "", page)
m = re.search(r"<style>([\s\S]*?)</style>", page)
c = re.sub(r"/\*[\s\S]*?\*/", "", m.group(1))
c = re.sub(r"\n\s*\n", "\n", c)
c = re.sub(r"^\s+", "", c, flags=re.M)
page = page[: m.start(1)] + c + page[m.end(1):]
page = re.sub(r"\n\s*\n", "\n", page)

blob = gzip.compress(page.encode("utf-8"), 9)

lines = []
for i in range(0, len(blob), 20):
    lines.append(",".join(str(b) for b in blob[i:i+20]))
hex_body = ",\n".join(lines)

OUT.write_text(
    "/* AUTO-GENERATED by scripts/gen_web_ui.py — do not edit.\n"
    "   Source: roomcard-designer/harness/hcs-mock.html (approved v2 mock).\n"
    "   Served with Content-Encoding: gzip. */\n"
    "#pragma once\n"
    "#include <pgmspace.h>\n\n"
    f"static const unsigned int INDEX_GZ_LEN = {len(blob)};\n"
    "static const uint8_t INDEX_GZ[] PROGMEM = {\n" + hex_body + "\n};\n")
print(f"page {len(page)} B → gzip {len(blob)} B → {OUT}")
