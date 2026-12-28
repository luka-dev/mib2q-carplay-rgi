'use strict';
// Sample positions are expressed on the 48 kHz test timeline.
const SR=48000, chNames=['L','R','C','LFE','Ls','Rs','TFL','TFR'];
const db=x=>20*Math.log10(Math.max(1e-9,x));
const requireOk=(ok,reason)=>{if(!ok)throw Error(reason)};
const round=x=>Math.round(x*100)/100;
function planes(n,frames) {return Array.from({length:n},()=>new Float32Array(frames))}
function tag(buf,p,len){return String.fromCharCode(...new Uint8Array(buf,p,len))}
function wav(data,asFloat=false) {
  const n=data.length, size=asFloat?4:2, bytes=data[0].length*n*size;
  const result=new ArrayBuffer(44+bytes), view=new DataView(result);
  const text=(i,s)=>[...s].forEach((c,j)=>view.setUint8(i+j,c.charCodeAt(0)));
  const u32=(i,x)=>view.setUint32(i,x,true),u16=(i,x)=>view.setUint16(i,x,true);
  text(0,'RIFF');u32(4,36+bytes);text(8,'WAVEfmt ');u32(16,16);u16(20,asFloat?3:1);
  u16(22,n);u32(24,SR);u32(28,SR*size*n);u16(32,size*n);u16(34,size*8);text(36,'data');u32(40,bytes);
  const out=asFloat?new Float32Array(result,44):new Int16Array(result,44);
  for(let i=0;i<data[0].length;i++)for(let k=0;k<n;k++)
    out[i*n+k]=asFloat?data[k][i]:Math.round(Math.max(-1,Math.min(1,data[k][i]))*32767);
  return result;
}
function readWave(buf) {
  requireOk(buf.byteLength>=44 && tag(buf,0,4)==='RIFF' && tag(buf,8,4)==='WAVE','Нужен WAV PCM.');
  const d=new DataView(buf), u32=i=>d.getUint32(i,true), u16=i=>d.getUint16(i,true);
  let fmt,n,bits;
  for(let i=12;i+8<=buf.byteLength;){
    const id=tag(buf,i,4),len=u32(i+4);i+=8;
    requireOk(i+len<=buf.byteLength,'Неполный WAV');
    if(id==='fmt '){
      fmt=u16(i);n=u16(i+2); bits=u16(i+14);
      if(fmt===65534 && len>=40)fmt=u16(i+24);
      requireOk(u32(i+4)===SR && n>0 && n<=8 && ((fmt===3&&bits===32)||(fmt===1&&[16,24,32].includes(bits))),
        'WAV должен быть 48 кГц, PCM16/24/32 или float32');
    }
    if(id==='data'){
      const frames=len/(n*bits/8);
      requireOk(Number.isInteger(frames)&&frames>0&&frames<=SR*120,'Длительность WAV до 120 с');
      const out=planes(n,frames);
      for(let k=0;k<frames;k++)for(let c=0;c<n;c++){
        const p=i+(k*n+c)*bits/8;
        const v=fmt===3?d.getFloat32(p,true):bits===16?d.getInt16(p,true)/32768:
          bits===24?(d.getInt8(p+2)*65536+u16(p))/8388608:d.getInt32(p,true)/2147483648;
        requireOk(Number.isFinite(v),'Повреждённый WAV');
        out[c][k]=v;
      }
      return out;
    }
    i+=len+(len%2);
  }
  throw Error('Нет данных WAV');
}
function parseAB(buf) {
  const end=buf.byteLength-8;
  requireOk(end>8 && tag(buf,0,8)==='CPAB0001' && tag(buf,end,8)==='CPABDONE','Нет завершающей метки CPAB. Повторите запись.');
  const d=new DataView(buf), u=i=>d.getUint32(i,true);
  const packets=[[],[]];
  for(let p=8;p<end;){
    requireOk(p+32<=end,'Обрыв заголовка CPAB');
    const [id,n,rate,frames,ms,seq,flags,kind]=Array.from({length:8},(_,i)=>u(p+4*i));
    const q=packets[Number(id===3)];
    requireOk([1,2,3].includes(id)&&[2,6,8].includes(n)&&rate===SR&&frames<=512&&seq===q.length&&seq<150000,
              'Неверный формат или пропуск CPAB');
    p+=32;
    q.push({id,n,kind,ms,frames,p,flags});
    p+=frames*n*(id===2?2:4);
    requireOk(p<=end,'Обрыв CPAB');
  }
  const blocks=[];
  // Ignore startup and teardown at the edges only. Never splice across a gap.
  const tracks=packets.map(q=>{
    const good=x=>!x.flags && x.frames>0;
    const first=q.findIndex(good);
    requireOk(first>=0,'Нет чистой пары A/B. Проверьте тип потока и лабораторную сборку.');
    let last=q.length-1;
    while(!good(q[last]))last--;
    const {id,n,kind,ms:firstMs}=q[first];
    const t={id,n,kind,firstMs,lastMs:q[last].ms,frames:0,trimmed:first+q.length-1-last};
    for(const x of q.slice(first,last+1)){
      requireOk(good(x)&&x.id===id&&x.n===n&&x.kind===kind,
        'Смена формата, пауза или потеря кадров внутри записи. Повторите дубль.');
      t.frames+=x.frames;
      requireOk(t.frames<=SR*60,'Слишком длинный CPAB');
      blocks.push({t,p:x.p,frames:x.frames});
    }
    return t;
  });
  const [a,b]=tracks;
  requireOk(a.frames>0 && b.frames>0 && a.id===b.kind && a.kind===({2:1,6:2,8:3})[a.n],
    'Нет пары A/B с одинаковым источником или неизвестна раскладка.');
  for(const t of tracks){t.x=planes(t.n,t.frames);t.pos=0}
  for(const {t,p,frames} of blocks){
    let at=p;
    for(let i=0;i<frames;i++,t.pos++)for(let c=0;c<t.n;c++){
      const v=t.id===1?d.getFloat32(at,true):t.id===2?d.getInt16(at,true)/32768:d.getInt32(at,true)/2147483648;
      requireOk(Number.isFinite(v),'Ошибка PCM');
      t.x[c][t.pos]=v;at+=t.id===2?2:4;
    }
  }
  // Preserve raw 8ch index order. Never infer height/centre from channel count alone.
  if(a.n===6)a.x=[1,2,0,5,3,4].map(c=>a.x[c]);
  return {a:a.x,b:b.x,mode:a.id===1?'buffered':'realtime',
    source:a.n,output:b.n,info:tracks.map(({x,pos,...header})=>header)};
}
function fft(r,i,inv=false) {
  const n=r.length;
  for(let j=1,k=0;j<n;j++){
    let b=n>>1;
    for(;k&b;b>>=1)k^=b;
    k^=b;
    if(j<k){let t=r[k];r[k]=r[j];r[j]=t;t=i[k];i[k]=i[j];i[j]=t}
  }
  for(let m=2;m<=n;m*=2){
    const w=(inv?2:-2)*Math.PI/m,wr=Math.cos(w),wi=Math.sin(w);
    for(let j=0;j<n;j+=m){
      let cr=1,ci=0;
      for(let k=j;k<j+m/2;k++){
        const l=k+m/2,tr=cr*r[l]-ci*i[l],ti=cr*i[l]+ci*r[l];
        r[l]=r[k]-tr;i[l]=i[k]-ti;r[k]+=tr;i[k]+=ti;
        const t=cr*wr-ci*wi;ci=cr*wi+ci*wr;cr=t;
      }
    }
  }
  if(inv)for(let j=0;j<n;j++){r[j]/=n;i[j]/=n}
}
function spectrum(x,n){
  const r=new Float64Array(n),i=new Float64Array(n);r.set(x);fft(r,i);return {r,i};
}
function correlate(x,y){
  const n=2**Math.ceil(Math.log2(x.length+y.length));
  const a=spectrum(x,n),b=spectrum(y,n);
  for(let j=0;j<n;j++){
    const r=a.r[j]*b.r[j]+a.i[j]*b.i[j];
    a.i[j]=a.r[j]*b.i[j]-a.i[j]*b.r[j];a.r[j]=r;
  }
  fft(a.r,a.i,true);
  return a.r;
}
function energy(x,start=0,end=x.length){
  let sum=0;for(let i=start;i<end;i++)sum+=x[i]*x[i];return sum;
}
function level(x,a=0,b=x.length){return round(db(Math.sqrt(energy(x,a,b)/(b-a))))}
function peak(x){
  let v=0;for(const f of x)v=Math.max(v,Math.abs(f));return v;
}
function chirp(lo,hi,len){
  const T=len/SR, k=Math.log(hi/lo)/T;
  return Float32Array.from({length:len},(_,j)=>{
    const t=j/SR,fade=Math.sin(Math.min(1,t/.012,(T-t)/.012)*Math.PI/2);
    return 10**(-24/20)*Math.sin(2*Math.PI*lo/k*Math.expm1(t*k))*fade*fade;
  });
}
function marker(x,which,len){
  const s=which==='start'?chirp(1800,8400,len):chirp(8400,1800,len);
  // FFT correlation at half rate and fine alignment at full rate.
  const half=z=>Float32Array.from({length:Math.floor(z.length/2)},(_,i)=>z[2*i]);
  const coarse=correlate(half(s),half(x));
  let best=0;
  for(let i=0;i<=(x.length-s.length)/2;i++)if(Math.abs(coarse[i])>Math.abs(coarse[best]))best=i;
  let at=0,score=0;
  for(let j=Math.max(0,2*best-5);j<=Math.min(2*best+5,x.length-len);j++){
    let v=0;for(let i=0;i<len;i++)v+=s[i]*x[i+j];
    const value=Math.abs(v)/Math.sqrt(energy(s)*energy(x,j,j+len)+1e-30);
    if(value>score){at=j;score=value}
  }
  requireOk(score>.09,'Слабая или отсутствующая метка '+which+'. Проверьте дубль и выбранный файл.');
  return {at,score:round(score)};
}
function timing(x,meta){
  const p=meta.parts,begin=p[0],end=p[p.length-1];
  const start=marker(x,'start',begin.length),finish=marker(x,'end',end.length);
  const ratio=(finish.at-start.at)/(end.start-begin.start);
  requireOk(Math.abs(ratio-1)<.003,'Метки не совпали. Проверьте формат, обрезку или прерывания.');
  return {offset:start.at-ratio*begin.start,ratio,ppm:round((ratio-1)*1e6),start,finish};
}
function slice(x,t,pos,n){
  const a=t.offset+t.ratio*pos;
  requireOk(a>=0&&a+(n-1)*t.ratio+1<x.length,'Неполное окно сигнала');
  const out=new Float32Array(n);
  for(let i=0;i<n;i++){
    const u=a+i*t.ratio,j=Math.floor(u),f=u-j;
    // Four-point Lagrange interpolation reduces HF droop from clock correction.
    out[i]=x[j]*(1-f)*(1+f)*(2-f)/2+x[j+1]*f*(1+f)*(2-f)/2
          -(x[j-1]||0)*f*(1-f)*(2-f)/6-(x[j+2]||0)*f*(1-f)*(1+f)/6;
  }
  return out;
}
function correction(curve,hz){
  let i=1;
  while(i<curve.length-1&&curve[i][0]<hz)i++;
  const [a,x]=curve[i-1],[b,y]=curve[i];
  return x+(y-x)*Math.log(hz/a)/Math.log(b/a);
}
function response(mic,clock,part,cal){
  const n=131072,lead=Math.round(.04*SR);
  const src=chirp(part.lo,part.hi,part.length), x=new Float32Array(n);
  x.set(src,lead);
  const X=spectrum(x,n);
  const y=slice(mic,clock,part.start-lead,part.length+lead+Math.round(.28*SR));
  const Y=spectrum(y,n);
  let maxPow=0;
  for(let k=0;k<=n/2;k++)maxPow=Math.max(maxPow,X.r[k]**2+X.i[k]**2);
  const re=Y.r,im=Y.i;
  for(let k=0;k<n;k++){
    const f=Math.min(k,n-k)*SR/n;
    const a=X.r[k],b=X.i[k],c=re[k],d=im[k];
    const w=f<part.lo||f>part.hi?0:1/(a*a+b*b+maxPow*1e-5);
    re[k]=(a*c+b*d)*w;im[k]=(a*d-b*c)*w;
  }
  const curve=[];
  // Smoothed magnitude. Phase is the raw complex phase at the nearest bin.
  for(let hz=part.lo*1.12;hz<part.hi/1.10;hz*=2**(1/12)){
    const freq=hz*n/SR, k=Math.round(freq);
    const l=Math.floor(freq*2**(-1/12)),h=Math.ceil(freq*2**(1/12));
    let power=0;for(let j=l;j<=h;j++)power+=re[j]*re[j]+im[j]*im[j];
    curve.push([round(hz),round(db(Math.sqrt(power/(h-l+1)))-correction(cal,hz)),
      round(Math.atan2(im[k],re[k])*180/Math.PI)]);
  }
  fft(re,im,true);
  let pos=0;
  for(let j=-lead;j<lead*2;j++)if(Math.abs(re[(j+n)%n])>Math.abs(re[(pos+n)%n]))pos=j;
  const impulse=[];
  for(let j=-lead;j<lead*4;j+=12){
    let value=0;for(let k=j;k<j+12;k++)if(Math.abs(re[(n+k)%n])>Math.abs(value))value=re[(n+k)%n];
    impulse.push([round(1000*j/SR),value]);
  }
  const noise=slice(mic,clock,part.start-lead,lead);
  return {curve,impulse,peakMs:1000*pos/SR,rms:level(y,lead,lead+part.length),
          contrast:round(level(y,lead,lead+part.length)-level(noise))};
}
function channelLevels(row,t,p) {
  return row.map(x=>level(slice(x,t,p.start,p.length)));
}
function measure(mic,meta,cal,ab){
  const n=meta.channels.length;
  requireOk(!ab||ab.source===n,'На входе MMI '+ab?.source+' каналов. Для этого теста нужно '+n+'. Возможен стереодаунмикс на телефоне.');
  requireOk(peak(mic)<.999,'Перегрузка микрофона. Уменьшите уровень записи.');
  const clocks={mic:timing(mic,meta)};
  if(ab){clocks.a=timing(mix(ab.a),meta);clocks.b=timing(mix(ab.b),meta)}
  const rows=[],warnings=[];
  for(const p of meta.parts.slice(1,-1)){
    const row={type:p.tag,name:p.channels.map(i=>chNames[i]).join('+')};
    if(ab){
      row.a=channelLevels(ab.a,clocks.a,p);row.b=channelLevels(ab.b,clocks.b,p);
      if(p.tag==='sweep'){
        const c=p.channels[0],other=Math.max(...row.a.filter((_,j)=>j!==c));
        if(row.a[c]<-70 || row.a[c]-other<12)warnings.push(row.name+' · вход не изолирован, проверьте карту каналов');
        if(Math.max(...row.b)<-80)warnings.push(row.name+' · слабый выход B');
        else if(row.b.indexOf(Math.max(...row.b))!==c)warnings.push(row.name+' · максимум B на другом канале');
      }
    }
    if(p.tag==='sweep'){
      Object.assign(row,response(mic,clocks.mic,p,cal));
      if(row.contrast<12)warnings.push(row.name+' · слабый сигнал относительно паузы');
      row.delay=round(row.peakMs-(rows[0]?.peakMs??row.peakMs));
    } else row.rms=level(slice(mic,clocks.mic,p.start,p.length));
    rows.push(row);
  }
  if(!ab)warnings.push('Нет A/B. Входной формат и маршрутизация не подтверждены.');
  return {mode:meta.name,clocks,rows,warnings};
}
function mix(data,step=1){
  const x=new Float32Array(Math.floor(data[0].length/step));
  for(const channel of data)for(let i=0;i<x.length;i++){
    let sum=0;
    for(let j=0;j<step;j++)sum+=channel[i*step+j];
    x[i]+=sum/(step*data.length);
  }
  return x;
}
// Match a continuous music excerpt, using three independent sections to check
// the lag. Insufficient agreement is a failed take, never a forced match.
function match(x,y){
  const rate=SR/8;
  const limit=Math.floor(Math.min(x.length,y.length)*.5);
  requireOk(limit>rate*2,'Слишком короткий фрагмент. Запишите по 15–25 с.');
  const corr=correlate(x,y);
  let best=0;
  for(let k=limit-x.length;k<=y.length-limit;k++)
    if(Math.abs(corr[(k+corr.length)%corr.length])>Math.abs(corr[(best+corr.length)%corr.length]))best=k;
  const start=Math.max(0,-best),end=Math.min(x.length,y.length-best);
  const width=Math.floor((end-start)/3);
  const margin=Math.floor(rate*.08);
  const hits=[];
  for(let p=start;p+width<=end;p+=width){
    const a=x.subarray(p+margin,p+width-margin);
    const b=y.subarray(p+best,p+best+width);
    const r=correlate(a,b);
    let j=0;
    for(let i=1;i<=margin*2;i++)if(Math.abs(r[i])>Math.abs(r[j]))j=i;
    const score=Math.abs(r[j])/Math.sqrt(energy(a)*energy(b,j,j+a.length)+1e-30);
    if(score>.08)hits.push({lag:best+j-margin,score:round(score)});
  }
  requireOk(hits.length>=2,'Нет устойчивой корреляции. Проверьте, что записан один и тот же фрагмент.');
  const lags=hits.map(h=>h.lag).sort((a,b)=>a-b);
  requireOk(lags.at(-1)-lags[0]<rate*.015,'Разброс задержки слишком велик. Попробуйте другой фрагмент.');
  const offset=lags[Math.floor(lags.length/2)]*8;
  return {offset,ms:round(offset*1000/SR),hits};
}
function voiceBand(x,from,n){
  const size=4096;
  const w=Float64Array.from({length:size},(_,i)=>.5-.5*Math.cos(2*Math.PI*i/size));
  const r=new Float64Array(size),im=new Float64Array(size);
  let power=0,count=0;
  for(let p=from;p+size<=from+n;p+=size){
    for(let k=0;k<size;k++)r[k]=w[k]*x[p+k];
    im.fill(0);fft(r,im);
    for(let k=Math.ceil(300*size/SR);k<=3500*size/SR;k++)power+=2*(r[k]**2+im[k]**2);
    count++;
  }
  return round(db(Math.sqrt(power/(count*size*energy(w)))));
}
function music(mic,ab){
  requireOk(ab,'Для сравнения фрагмента требуется файл A/B.');
  requireOk(peak(mic)<.999,'Перегрузка микрофона');
  const b=mix(ab.b,8);
  const clocks={a:match(b,mix(ab.a,8)),mic:match(b,mix([mic],8))};
  const a0=clocks.a.offset,c0=clocks.mic.offset;
  const start=Math.max(0,-a0,-c0),end=Math.min(ab.a[0].length-a0,ab.b[0].length,mic.length-c0);
  requireOk(end-start>3*SR,'Мало общей записи.');
  const rows=[];
  for(const [name,fn] of [['Полная полоса',(x,p,n)=>level(x,p,p+n)],['300–3500 Гц',voiceBand]]){
    const rms=(x,shift)=>fn(x,start+shift,end-start);
    rows.push({name,type:'music',a:ab.a.map(x=>rms(x,a0)),b:ab.b.map(x=>rms(x,0)),rms:rms(mic,c0)});
  }
  return {mode:'REF',clocks,seconds:round((end-start)/SR),rows,
    warnings:['Уровни общей части. Полоса 300–3500 Гц включает инструменты. Сдвиги относительно начала файла B не равны задержке тракта.']};
}
