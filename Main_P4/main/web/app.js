"use strict";
const $=id=>document.getElementById(id);
const all=s=>[...document.querySelectorAll(s)];

/* Thanh tab chung: <body data-tab="..."> */
$("nav").innerHTML='<div class="nav-in"><img src="/logo.png" alt="HBQ Technology"><nav class="tabs">'
  +[["/","Tổng quan"],["camera.html","Camera"],["imu.html","Cảm biến"],["connect.html","Kết nối"],["settings.html","Cài đặt"]]
  .map(([u,n])=>`<a href="${u}"${document.body.dataset.tab===n?' class="on"':""}>${n}</a>`).join("")+'</nav><span id="link"></span></div>';

const text=(id,t,cls)=>{const e=$(id);if(!e)return;e.textContent=t;if(cls!==undefined)e.className="status-value "+cls;};
const esc=s=>String(s).replace(/[&<>"]/g,c=>({"&":"&amp;","<":"&lt;",">":"&gt;",'"':"&quot;"}[c]));
const rate=b=>b<1024?b.toFixed(0)+" B/s":b<1048576?(b/1024).toFixed(1)+" KB/s":(b/1048576).toFixed(2)+" MB/s";
const uptime=s=>{const d=Math.floor(s/86400),h=Math.floor(s/3600)%24,m=Math.floor(s/60)%60;return(d?d+" ngày ":"")+(h||d?h+" giờ ":"")+m+" phút "+(d||h?"":s%60+" giây");};
const dateOf=t=>t?new Date(t*1000).toLocaleString("vi-VN",{day:"2-digit",month:"2-digit",year:"numeric",hour:"2-digit",minute:"2-digit"}):"—";
const left=t=>{const s=t-Date.now()/1000;if(s<=0)return"đã hết hạn";const d=Math.floor(s/86400),h=Math.floor(s/3600)%24,m=Math.floor(s/60)%60;return"còn "+(d?d+" ngày ":"")+h+" giờ "+(d?"":m+" phút");};

function notify(msg,bad){
  all(".notification").forEach(n=>n.remove());
  const n=document.createElement("div");n.className="notification"+(bad?" err":"");n.textContent=msg;document.body.appendChild(n);
  setTimeout(()=>n.remove(),4000);
}
const hide=s=>s?s.slice(0,2)+"••••••••••":"";
const openModal=id=>$(id).classList.add("active");
const closeModal=id=>$(id).classList.remove("active");
function copyText(t){
  const a=document.createElement("textarea");a.value=t;document.body.appendChild(a);a.select();
  const ok=document.execCommand("copy");a.remove();notify(ok?"Đã sao chép":"Không sao chép được",!ok);
}

/* Lệnh console của board */
const quote=s=>'"'+s.replace(/\\/g,"\\\\").replace(/"/g,'\\"')+'"';
async function cmd(line,out){
  if(out)$(out).textContent="Đang chạy...";
  try{
    const r=await fetch("/api/cmd",{method:"POST",headers:{"X-UAVLink":"1"},body:line});
    const t=(await r.text()).trimEnd();
    if(out)$(out).textContent=t||"Xong";
    return t;
  }catch(e){
    if(out)$(out).textContent="Board không trả lời (có thể đang khởi động lại).";
    return null;
  }
}

/* Mã truy cập đầy đủ: board chỉ trả khi có header riêng này. */
const getKey=async()=>(await fetch("/api/key",{cache:"no-store",headers:{"X-UAVLink":"1"}})).json();
const isOn=s=>s.server.state==="Đã kết nối";
const authPost=(path,body="")=>fetch(path,{method:"POST",headers:{"X-UAVLink":"1"},body,cache:"no-store"});
/* Board tự đẩy số liệu, trang không phải hỏi. each(s): mỗi giây một lần, each(null) khi mất liên lạc.
   more.imu(s): 10 lần/giây, bằng nhịp gửi MAVLink lên server. more.net(d): điểm đo mạng mới, 10 giây/lần.
   Tab bị ẩn thì đóng luồng để nhường chỗ cho máy khác. */
function live(each,more={}){
  let es=null,timer=0,S=null,shown=true,nextAuthCheck=0,probe=null;
  const link=(t,ok)=>{$("link").textContent="● "+t;$("link").className=ok?"status-ok":"status-err";};
  const close=()=>{clearTimeout(timer);probe?.abort();probe=null;if(es)es.close();es=null;S=null;};
  const beat=source=>{clearTimeout(timer);timer=setTimeout(()=>lost(source),4000);};
  async function lost(source){
    if(es!==source)return;
    close();link("Đang chờ luồng trực tiếp");each(null);
    if(!shown||document.hidden)return;
    if(Date.now()>=nextAuthCheck){
      nextAuthCheck=Date.now()+15000;
      const attempt=probe=new AbortController();
      const timeout=setTimeout(()=>attempt.abort(),2000);
      try{
        const r=await fetch("/api/auth",{cache:"no-store",signal:attempt.signal});
        const state=await r.json();
        if(probe===attempt&&!state.authenticated){location.replace("/login.html");return;}
      }catch(error){}
      finally{clearTimeout(timeout);}
      if(probe!==attempt)return;
      probe=null;
    }
    timer=setTimeout(open,1000+Math.random()*400);
  }
  function open(){
    if(es||!shown||document.hidden)return;
    const source=es=new EventSource("/api/live"+(more.imu?"?f":""));
    beat(source);
    source.addEventListener("s",e=>{if(es!==source)return;S=JSON.parse(e.data);nextAuthCheck=0;beat(source);link("Trực tuyến",1);each(S);if(more.imu)more.imu(S);});
    source.addEventListener("i",e=>{if(es!==source)return;beat(source);if(S&&more.imu){Object.assign(S.imu,JSON.parse(e.data));more.imu(S);}});
    source.addEventListener("n",e=>{if(es===source&&more.net)more.net(JSON.parse(e.data));});
    source.onerror=()=>lost(source);
  }
  document.addEventListener("visibilitychange",()=>document.hidden?close():open());
  addEventListener("pagehide",()=>{shown=false;close();});
  addEventListener("pageshow",()=>{shown=true;open();});
  open();
}

/* Hình mạch nhìn từ phía sau: MŨI hướng ra xa người xem. Trục thân FRD (X mũi, Y phải, Z xuống). */
function attitude(id,rpy){
  const c=$(id),dp=devicePixelRatio||1,w=c.clientWidth,h=c.clientHeight;c.width=w*dp;c.height=h*dp;
  const x=c.getContext("2d");x.scale(dp,dp);
  const S=Math.min(w,h)*.38,el=.6,[r,p,y]=[rpy[0],rpy[1],0].map(v=>v*Math.PI/180);
  const cr=Math.cos(r),sr=Math.sin(r),cp=Math.cos(p),sp=Math.sin(p),cy=Math.cos(y),sy=Math.sin(y);
  const body=([a,b,c])=>[cy*cp*a+(cy*sp*sr-sy*cr)*b+(cy*sp*cr+sy*sr)*c,sy*cp*a+(sy*sp*sr+cy*cr)*b+(sy*sp*cr-cy*sr)*c,-sp*a+cp*sr*b+cp*cr*c];
  const view=([n,e,d])=>[w/2+e*S,h/2-(-d*Math.cos(el)+n*Math.sin(el))*S,n*Math.cos(el)+d*Math.sin(el)];
  const line=(a,b,col,t)=>{const A=view(a),B=view(b);x.strokeStyle=col;x.lineWidth=t;x.beginPath();x.moveTo(A[0],A[1]);x.lineTo(B[0],B[1]);x.stroke();return B;};
  for(let i=-3;i<=3;i++){const k=i*.4;line([k,-1.2,.6],[k,1.2,.6],"#e2e8f0",1);line([-1.2,k,.6],[1.2,k,.6],"#e2e8f0",1);}
  const X=.75,Y=.55,Z=.09,V=[[X,Y,Z],[X,-Y,Z],[-X,-Y,Z],[-X,Y,Z],[X,Y,-Z],[X,-Y,-Z],[-X,-Y,-Z],[-X,Y,-Z]].map(v=>view(body(v)));
  [[[4,5,6,7],"#0f766e"],[[0,1,2,3],"#94a3b8"],[[0,1,5,4],"#f59e0b"],[[2,3,7,6],"#0e7490"],[[0,3,7,4],"#155e75"],[[1,2,6,5],"#155e75"]]
    .map(([f,col])=>[f,col,f.reduce((s,i)=>s+V[i][2],0)]).sort((a,b)=>b[2]-a[2])
    .forEach(([f,col])=>{x.fillStyle=col;x.strokeStyle="#fff";x.lineWidth=1;x.beginPath();f.forEach(i=>x.lineTo(V[i][0],V[i][1]));x.closePath();x.fill();x.stroke();});
  const e=line(body([0,0,-.1]),body([1.25,0,-.1]),"#f59e0b",4);x.fillStyle="#b45309";x.font="bold 14px sans-serif";x.textAlign="center";x.fillText("MŨI",e[0],e[1]-6);
}
