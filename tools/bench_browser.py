#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7
"""Browser smoothness benchmark, run on the desktop: Brave with a throw-away profile, driven over the DevTools protocol (tools/rn_cdp.py next to this file).
Measures the frame intervals of an animated page (DOM only, and WebGL: a light shader, many draws, a heavy shader, and the WebGL Aquarium sample, from webglsamples.org or from the address in AQUARIUM (a local copy)) the time from opening a tab to its second frame,
and a hash of the pixels of a WebGL scene that changes state at every draw (gl_state: must be equal before and after a change to the plug-in).
Usage: [ONLY=test,...] bench_browser.py [label]      (inside the login session: sudo launchctl asuser UID sudo -u USER python3 bench_browser.py)
Prints one line per test and appends the results as JSON to bench_browser.jsonl next to this file."""
import json, os, shutil, socket, subprocess, sys, tempfile, time, urllib.parse, urllib.request
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rn_cdp

PORT = 9333
ONLY = [t for t in os.environ.get("ONLY", "").split(",") if t]      # names of tests to run (all without it)
APP = "/Applications/Brave Browser.app/Contents/MacOS/Brave Browser"
FRAMES = """new Promise(r=>{const t=[];let last=performance.now();const end=last+%d;function f(n){const d=performance.now();t.push(d-last);last=d;%s;
 if(d<end)requestAnimationFrame(f);else{t.shift();const s=[...t].sort((a,b)=>a-b);r(JSON.stringify({fps:+(1000*t.length/t.reduce((a,b)=>a+b,0)).toFixed(1),median:+s[s.length>>1].toFixed(1),p95:+s[Math.floor(s.length*.95)].toFixed(1),max:+s[s.length-1].toFixed(1),long:t.filter(x=>x>20).length,n:t.length}))}}requestAnimationFrame(f)})"""
DOM = "data:text/html,<body style='margin:0;background:%23223;overflow:hidden'>" + "<div class=b style='position:absolute;width:300px;height:200px;border-radius:20px;background:linear-gradient(%23f80,%2308f);box-shadow:0 0 40px %23000'></div>" * 12 + "<script>let k=0;function step(){k++;document.querySelectorAll('.b').forEach((e,i)=>e.style.transform='translate('+(400+300*Math.sin(k/30+i))+'px,'+(300+200*Math.cos(k/20+i))+'px)')}</script>"
GL = """data:text/html,<body style='margin:0;overflow:hidden'><canvas id=c style='width:100vw;height:100vh'></canvas><script>
const c=document.getElementById('c');c.width=innerWidth;c.height=innerHeight;const g=c.getContext('webgl');let k=0,u;
const S=(t,s)=>{const o=g.createShader(t);g.shaderSource(o,s);g.compileShader(o);return o};const p=g.createProgram();
g.attachShader(p,S(g.VERTEX_SHADER,'attribute vec2 a;void main(){gl_Position=vec4(a,0,1);}'));
g.attachShader(p,S(g.FRAGMENT_SHADER,'precision highp float;uniform float t;void main(){vec2 q=gl_FragCoord.xy/900.-1.;float s=0.;for(int i=0;i<LOOPS;i++){q=vec2(q.x*q.x-q.y*q.y,2.*q.x*q.y)+vec2(sin(t)*.4,.3);s+=length(q)*.01;q=clamp(q,-2.,2.);}gl_FragColor=vec4(fract(s),fract(s*2.),t-floor(t),1);}'));
g.linkProgram(p);g.useProgram(p);g.bindBuffer(g.ARRAY_BUFFER,g.createBuffer());g.bufferData(g.ARRAY_BUFFER,new Float32Array([-1,-1,3,-1,-1,3]),g.STATIC_DRAW);g.enableVertexAttribArray(0);g.vertexAttribPointer(0,2,g.FLOAT,false,0,0);u=g.getUniformLocation(p,'t');g.viewport(0,0,c.width,c.height);
function step(){k++;g.uniform1f(u,k/60);for(let i=0;i<DRAWS;i++){g.uniform1f(u,k/60+i);g.drawArrays(g.TRIANGLES,0,3)}}</script>""".replace("\n", "")

# Pixel check: 900 draws per frame from a fixed random sequence, each with some of the state changed (program, texture, uniforms, viewport, scissor, blending and its constant, depth, stencil,
# vertex and index buffer). Prints a hash of the pixels of each of 6 frames: two builds of the plug-in must print the same ones.
STATE = """<canvas id=c width=640 height=480></canvas><script>
const g=c.getContext('webgl',{depth:true,stencil:true,antialias:false,preserveDrawingBuffer:true});let z=12345;const R=n=>{z=(Math.imul(z,1103515245)+12345)&0x7fffffff;return (z>>8)%n};
const S=(t,s)=>{const o=g.createShader(t);g.shaderSource(o,s);g.compileShader(o);return o};
const P=f=>{const p=g.createProgram();g.attachShader(p,S(g.VERTEX_SHADER,'attribute vec3 a;uniform vec4 o;varying vec2 v;void main(){v=a.xy;gl_Position=vec4(a.xy*o.zw+o.xy,a.z,1);}'));g.attachShader(p,S(g.FRAGMENT_SHADER,'precision highp float;varying vec2 v;uniform vec4 k;uniform sampler2D t,w;'+f));g.bindAttribLocation(p,0,'a');g.linkProgram(p);return {p,o:g.getUniformLocation(p,'o'),k:g.getUniformLocation(p,'k'),t:g.getUniformLocation(p,'t'),w:g.getUniformLocation(p,'w')}};
const pr=[P('void main(){gl_FragColor=k;}'),P('void main(){gl_FragColor=texture2D(t,v)*k;}'),P('void main(){gl_FragColor=texture2D(t,v)*.5+texture2D(w,v.yx)*k;}')];
const tx=[...Array(5)].map((_,i)=>{const t=g.createTexture();g.bindTexture(g.TEXTURE_2D,t);const d=new Uint8Array(16*16*4);for(let j=0;j<d.length;j++)d[j]=R(256);g.texImage2D(g.TEXTURE_2D,0,g.RGBA,16,16,0,g.RGBA,g.UNSIGNED_BYTE,d);g.texParameteri(g.TEXTURE_2D,g.TEXTURE_MIN_FILTER,g.NEAREST);g.texParameteri(g.TEXTURE_2D,g.TEXTURE_MAG_FILTER,g.NEAREST);return t});
const vb=[...Array(4)].map((_,i)=>{const b=g.createBuffer();g.bindBuffer(g.ARRAY_BUFFER,b);const a=[];for(let j=0;j<36;j++)a.push(R(200)/100-1,R(200)/100-1,R(100)/100);g.bufferData(g.ARRAY_BUFFER,new Float32Array(a),g.STATIC_DRAW);return b});
const ib=[...Array(3)].map(()=>{const b=g.createBuffer();g.bindBuffer(g.ELEMENT_ARRAY_BUFFER,b);g.bufferData(g.ELEMENT_ARRAY_BUFFER,new Uint16Array([...Array(30)].map(()=>R(36))),g.STATIC_DRAW);return b});
g.enableVertexAttribArray(0);g.viewport(0,0,640,480);let q=pr[0];
const mut=[()=>{q=pr[R(3)];g.useProgram(q.p);g.uniform1i(q.t,0);g.uniform1i(q.w,1)},()=>g.uniform4f(q.k,R(100)/100,R(100)/100,R(100)/100,R(100)/100),()=>g.uniform4f(q.o,R(200)/100-1,R(200)/100-1,R(80)/100,R(80)/100),
()=>{g.activeTexture(g.TEXTURE0+R(2));g.bindTexture(g.TEXTURE_2D,tx[R(5)])},()=>g.viewport(R(200),R(200),100+R(500),100+R(400)),()=>{R(3)?g.enable(g.SCISSOR_TEST):g.disable(g.SCISSOR_TEST);g.scissor(R(300),R(300),50+R(400),50+R(300))},
()=>{R(2)?g.enable(g.BLEND):g.disable(g.BLEND);g.blendFunc([g.ONE,g.SRC_ALPHA,g.CONSTANT_COLOR][R(3)],[g.ZERO,g.ONE_MINUS_SRC_ALPHA,g.ONE_MINUS_CONSTANT_COLOR][R(3)])},()=>g.blendColor(R(100)/100,R(100)/100,R(100)/100,R(100)/100),
()=>{R(2)?g.enable(g.DEPTH_TEST):g.disable(g.DEPTH_TEST);g.depthFunc([g.LESS,g.LEQUAL,g.GREATER,g.ALWAYS][R(4)]);g.depthMask(!!R(2))},()=>{R(2)?g.enable(g.STENCIL_TEST):g.disable(g.STENCIL_TEST);g.stencilFunc([g.ALWAYS,g.EQUAL,g.LESS][R(3)],R(4),255);g.stencilOp(g.KEEP,g.KEEP,[g.INCR,g.REPLACE,g.KEEP][R(3)])},
()=>{g.bindBuffer(g.ARRAY_BUFFER,vb[R(4)]);g.vertexAttribPointer(0,3,g.FLOAT,false,0,12*R(3))},()=>g.bindBuffer(g.ELEMENT_ARRAY_BUFFER,ib[R(3)])];
mut.forEach(f=>f());g.bindBuffer(g.ARRAY_BUFFER,vb[0]);g.vertexAttribPointer(0,3,g.FLOAT,false,0,0);
function run(){const out=[];for(let f=0;f<6;f++){g.disable(g.SCISSOR_TEST);g.depthMask(true);g.clearColor(.1,.2,.3,1);g.clear(g.COLOR_BUFFER_BIT|g.DEPTH_BUFFER_BIT|g.STENCIL_BUFFER_BIT);for(let i=0;i<900;i++){for(let j=R(3);j>=0;j--)mut[R(mut.length)]();R(2)?g.drawElements(g.TRIANGLES,3*(1+R(8)),g.UNSIGNED_SHORT,0):g.drawArrays(g.TRIANGLES,3*R(3),3*(1+R(6)))}
const d=new Uint8Array(640*480*4);g.readPixels(0,0,640,480,g.RGBA,g.UNSIGNED_BYTE,d);let h=2166136261;for(const x of d)h=Math.imul(h^x,16777619);out.push((h>>>0).toString(16))}return out.join(' ')+' err '+g.getError()}</script>"""

def http(path, method="GET"):
    return json.load(urllib.request.urlopen(urllib.request.Request(f"http://127.0.0.1:{PORT}{path}", method=method), timeout=10))

class Page:
    def __init__(self, tab):
        self.id = tab["id"]; self.n = 0
        self.s = socket.create_connection(("127.0.0.1", PORT)); self.s.settimeout(40)
        self.s.sendall((f"GET /devtools/page/{self.id} HTTP/1.1\r\nHost: 127.0.0.1:{PORT}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
        b = b""
        while b"\r\n\r\n" not in b: b += self.s.recv(1)
    def call(self, method, **params):
        self.n += 1; rn_cdp.send(self.s, {"id": self.n, "method": method, "params": params})
        while True:
            m = rn_cdp.recv(self.s)
            if m.get("id") == self.n: return m.get("result", m)
    def js(self, e):
        r = self.call("Runtime.evaluate", expression=e, awaitPromise=True, returnByValue=True)
        return r.get("result", {}).get("value", r)

def main():
    label = sys.argv[1] if len(sys.argv) > 1 else "run"
    prof = tempfile.mkdtemp(prefix="rnbench-prof-")
    b = subprocess.Popen([APP, f"--user-data-dir={prof}", f"--remote-debugging-port={PORT}", "--remote-allow-origins=*", "--no-first-run", "--no-default-browser-check",
                          "--window-position=0,0", "--window-size=1920,1040", "about:blank"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    out = {"label": label, "time": time.strftime("%F %T")}
    try:
        for _ in range(60):
            try: http("/json/version"); break
            except Exception: time.sleep(0.5)
        time.sleep(5)
        pg = Page([t for t in http("/json/list") if t["type"] == "page"][0])
        gl = lambda loops, draws, div=1: GL.replace("LOOPS", str(loops)).replace("DRAWS", str(draws)).replace("=innerWidth", f"=innerWidth/{div}").replace("=innerHeight", f"=innerHeight/{div}")
        for name, url, step in (("dom", DOM, "step()"), ("gl_light", gl(1, 1), "step()"), ("gl_draws", gl(1, 5000, 8), "step()"), ("gl_heavy", gl(2000, 4), "step()"),
                                ("aquarium", os.environ.get("AQUARIUM", "https://webglsamples.org/aquarium/aquarium.html") + "?numFish=10000", "0")):
            if ONLY and name not in ONLY: continue
            pg.call("Page.navigate", url=url); time.sleep(8 if url.startswith("http") else 2.5); pg.call("Page.bringToFront")
            r = pg.js(FRAMES % (int(os.environ.get("DUR", "6000")), step)); out[name] = json.loads(r) if isinstance(r, str) else r
            print(f"{label:14s} {name:9s} {out[name]}", flush=True)
        if not ONLY or "gl_state" in ONLY:
            pg.call("Page.navigate", url="data:text/html," + urllib.parse.quote(STATE)); time.sleep(2)
            out["gl_state"] = pg.js("run()"); print(f"{label:14s} gl_state  {out['gl_state']}", flush=True)
        if ONLY and "newtab" not in ONLY: return
        pg.call("Page.navigate", url="about:blank"); time.sleep(1)
        ts, tabs = [], []
        for _ in range(12):
            t0 = time.time(); t = http("/json/new?chrome://newtab/", "PUT"); p = Page(t)
            p.js("new Promise(r=>requestAnimationFrame(()=>requestAnimationFrame(()=>r(1))))"); ts.append((time.time() - t0) * 1000); tabs.append(p); time.sleep(0.4)
        ts.sort(); out["newtab_ms"] = {"median": round(ts[6]), "max": round(ts[-1]), "min": round(ts[0])}
        print(f"{label:14s} newtab    {out['newtab_ms']}", flush=True)
    finally:
        b.terminate()
        try: b.wait(10)
        except Exception: b.kill()
        shutil.rmtree(prof, ignore_errors=True)
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "bench_browser.jsonl"), "a") as f: f.write(json.dumps(out) + "\n")
main()
