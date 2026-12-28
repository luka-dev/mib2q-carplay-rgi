const el=id=>document.getElementById(id),val=id=>el(id).value;
const say=(s,bad=false)=>{el('msg').textContent=s;el('msg').className=bad?'bad':''};
const label=id=>el(id).selectedOptions[0].textContent;
let mic=null,ab=null,report=null,ref=null,live=null,input=null,locked=false;
const player=new Audio('Signals/Cabin-2.0.wav');
player.preload='none';
function resetView(){
  report=ref=ab=null;
  el('results').hidden=true;el('compare').value='';
}
function stamp(){return new Date().toISOString().replace(/[:.]/g,'-')}
function name(){return [val('profile'),val('seat'),input?.stamp||stamp()].join('_')}
function save(data,file,type){
  const a=document.createElement('a');
  a.href=URL.createObjectURL(new Blob([data],{type}));a.download=file;a.click();
  setTimeout(()=>URL.revokeObjectURL(a.href),60000);
}
function busy(active){
  locked=active;
  for(const id of ['permission','micfile','abfile','run','clear','preview','seat','profile','mode'])
    el(id).disabled=active;
  el('device').disabled=active||el('device').options.length<2;
  el('record').disabled=active||el('device').selectedIndex<=0;
  el('stop').disabled=!live?.node;
}
function clearC(){
  resetView();mic=input=null;el('micfile').value='';el('source').textContent='';
  el('saveC').hidden=true;el('timer').textContent='0.0 / 60 с';
  el('peak').textContent='Пик за дубль · — дБFS';el('bar').style.width='0%';
}
el('clear').onclick=()=>{
  clearC();el('abfile').value='';say('Новый дубль. Проверьте положение и профиль.');
};
el('profile').onchange=()=>{
  const p=val('profile');
  el('mode').value=p==='REF'?'music':p.startsWith('C')?'2':p.startsWith('B')?'6':'8';
  resetView();
};
for(const id of ['seat','mode','abfile','notes'])el(id).onchange=resetView;
el('preview').onclick=async()=>{
  if(!player.paused){player.pause();player.currentTime=0;return}
  try{await player.play();say('Воспроизведение на Mac. Для измерения CarPlay используйте iPhone.')}
  catch(e){say('Не удалось открыть Signals/Cabin-2.0.wav. Распакуйте всю папку.',true)}
};
player.onplay=()=>el('preview').textContent='Остановить пробу';
player.onpause=()=>el('preview').textContent='Стереопроба на Mac';
const isDayton=name=>/iMM[\s\-‑–]*6C\b/i.test(name);
const audioOptions={sampleRate:{ideal:SR},channelCount:{ideal:1},
  echoCancellation:false,noiseSuppression:false,autoGainControl:false};
const closeTracks=stream=>stream?.getTracks().forEach(t=>t.stop());
async function listInputs(stream){
  // One-time grants may expose labels/IDs only while a track is live.
  const track=stream.getAudioTracks()[0];
  requireOk(track?.readyState==='live','Chrome не открыл звуковой вход. Выберите iMM-6C и повторите.');
  const devices=await navigator.mediaDevices.enumerateDevices().catch(()=>[]);
  const inputs=devices.filter(d=>d.kind==='audioinput'&&d.deviceId&&d.label&&
    !['default','communications'].includes(d.deviceId));
  // With a browser-selected input the track itself can be the only named source.
  if(!inputs.some(d=>d.label===track.label)){
    inputs.push({label:track.label||'Вход, выбранный в Chrome',deviceId:''});
  }
  return inputs;
}
async function openSelected(){
  const selected=el('device').selectedOptions[0],name=selected.textContent;
  // Reacquire the grant before resolving IDs, which can rotate between requests.
  const initial=await navigator.mediaDevices.getUserMedia({audio:audioOptions});
  let chosen;
  try{
    const track=initial.getAudioTracks()[0];
    if(selected.value==='')chosen=initial;
    else{
      const inputs=await listInputs(initial);
      const named=inputs.filter(d=>d.label===name);
      const target=named.find(d=>d.deviceId===selected.value)||(named.length===1&&named[0]);
      requireOk(target,'Выбранный вход изменился. Нажмите «Найти микрофон» ещё раз.');
      if(!target.deviceId||target.deviceId===track.getSettings().deviceId)chosen=initial;
      else chosen=await navigator.mediaDevices.getUserMedia({audio:{...audioOptions,deviceId:{exact:target.deviceId}}});
    }
    const actual=chosen.getAudioTracks()[0];
    requireOk(actual?.readyState==='live'&&actual.label&&
      (actual.label===name||(isDayton(name)&&isDayton(actual.label))),
      'Chrome открыл другой вход. Выберите iMM-6C во всплывающем окне и повторите поиск.');
    return chosen;
  }catch(e){if(chosen!==initial)closeTracks(chosen);chosen=null;throw e}
  finally{if(chosen!==initial)closeTracks(initial)}
}
el('permission').onclick=async()=>{
  const select=el('device');
  select.replaceChildren(new Option('Выберите USB-микрофон',''));
  busy(true);
  let stream;
  try{
    requireOk(navigator.mediaDevices,'Откройте распакованный Cabin.html в Chrome или импортируйте WAV.');
    stream=await navigator.mediaDevices.getUserMedia({audio:audioOptions});
    const inputs=await listInputs(stream);
    for(const d of inputs)select.add(new Option(d.label,d.deviceId));
    const targets=inputs.filter(d=>isDayton(d.label));
    if(targets.length===1){
      select.selectedIndex=inputs.indexOf(targets[0])+1;
      say('Выбран '+label('device')+'. Готов к записи.');
    }else say('Выберите iMM-6C в списке. Если его нет, выберите его в Chrome и повторите поиск.');
  }catch(e){
    say(e.name==='NotAllowedError'?'Chrome не разрешил доступ. Разрешите микрофон для этой страницы.':e.message,true);
  }finally{closeTracks(stream);busy(false)}
};
el('device').onchange=()=>busy(locked);
function showLevel(v,max,frames){
  el('peak').textContent='Пик за дубль · '+round(db(max))+' дБFS';
  el('bar').style.width=Math.max(0,Math.min(100,(db(v)+75)*100/75))+'%';
  el('bar').style.background=max>=.999?'#ff8359':'#59deb6';
  el('timer').textContent=(frames/SR).toFixed(1)+' / 60 с';
}
function finish(error){
  const r=live;if(!r)return;
  live=null;
  r.stream?.getTracks().forEach(t=>t.stop());
  clearTimeout(r.timeout);r.node?.disconnect();r.ctx.close();busy(false);
  if(error||!r.size||!r.max){say(error||'Нет сигнала. Проверьте вход Mac.',true);return}
  mic=r.data.slice(0,r.size);input=r.info;
  el('saveC').hidden=false;el('source').textContent=[input.label,...input.warnings].join(' · ');
  say(r.max>=.999?'Перегрузка. Повторите дубль.':'Запись завершена. Сохраните WAV перед следующим дублем.',r.max>=.999);
}
el('stop').onclick=()=>finish();
el('record').onclick=async()=>{
  player.pause();player.currentTime=0;
  if(mic)el('abfile').value='';
  clearC();busy(true);
  try{
    const ctx=new AudioContext({sampleRate:SR});
    const r=live={ctx,data:new Float32Array(SR*60),size:0,max:0};
    await ctx.resume();
    r.stream=await openSelected();
    const track=r.stream.getAudioTracks()[0];
    const {echoCancellation,noiseSuppression,autoGainControl,sampleRate,channelCount}=track.getSettings();
    requireOk(!(echoCancellation||noiseSuppression||autoGainControl),'Включена обработка микрофона в браузере.');
    requireOk(ctx.sampleRate===SR,'Выберите 48 кГц в «Настройке Audio MIDI».');
    const warnings=[];
    if(sampleRate!==SR)warnings.push('Вход '+(sampleRate||'неизвестной частоты')+' Гц. Web Audio выводит 48 кГц. Проверьте настройку Audio MIDI.');
    if(channelCount>1)warnings.push('Использован первый канал микрофона.');
    r.info={label:track.label,warnings,sampleRate,channelCount,echoCancellation,noiseSuppression,autoGainControl,stamp:stamp()};
    const code="registerProcessor('raw',class extends AudioWorkletProcessor{process(inputs){"+
      "const x=inputs[0][0];if(x){const a=x.slice();this.port.postMessage([currentFrame,a],[a.buffer])}return true}})";
    await ctx.audioWorklet.addModule('data:text/javascript;base64,'+btoa(code));
    const node=r.node=new AudioWorkletNode(ctx,'raw');
    track.onended=()=>{if(r===live)finish('Микрофон отключён')};
    node.onprocessorerror=()=>{if(r===live)finish('Ошибка записи аудио')};
    node.port.onmessage=({data:[frame,block]})=>{
      if(r!==live)return;
      if(r.size&&frame!==r.next){finish('Обрыв микрофонной записи. Повторите дубль.');return}
      r.next=frame+block.length;
      const data=block.subarray(0,r.data.length-r.size);
      r.data.set(data,r.size);r.size+=data.length;
      r.recent=Math.max(r.recent||0,peak(data));r.max=Math.max(r.max,r.recent);
      if(!r.tick||r.size>=r.tick||r.size===r.data.length){
        showLevel(r.recent,r.max,r.size);r.recent=0;r.tick=r.size+SR/12;
      }
      if(r.size===r.data.length)finish();
    };
    ctx.createMediaStreamSource(r.stream).connect(node);node.connect(ctx.destination);
    busy(true);say(['Идёт запись · '+track.label+'. Запускайте сигнал на iPhone после старта A/B.',...warnings].join(' '));
    r.timeout=setTimeout(()=>{if(live===r)finish('Тайм-аут микрофона. Проверьте вход.')},65000);
  }catch(e){if(live)finish(e.message);else{busy(false);say(e.message,true)}}
};
el('saveC').onclick=e=>{e.preventDefault();save(wav([mic],true),name()+'_C.wav','audio/wav')};
el('saveC').href='#micfile';
el('micfile').onchange=async()=>{
  const f=el('micfile').files[0];clearC();if(!f)return;
  busy(true);
  try{
    requireOk(f.size<SR*121*4,'Нужен моно WAV до 120 с');
    const x=readWave(await f.arrayBuffer());
    requireOk(x.length===1,'Импортируйте моно WAV микрофона');
    mic=x[0];input={label:f.name,stamp:stamp(),imported:true};el('source').textContent=f.name;
    say('Импортирован '+f.name+' · '+round(mic.length/SR)+' с · пик '+round(db(peak(mic)))+' дБFS');
  }catch(e){say(e.message,true)}
  finally{busy(false)}
};
el('run').onclick=async()=>{
  busy(true);resetView();say('Сопоставляю дорожки…');
  try{
    await new Promise(r=>setTimeout(r,40));
    requireOk(mic,'Сначала запишите или импортируйте C.wav.');
    const file=el('abfile').files[0];
    if(file){
      requireOk(file.size<=160*1024*1024,'Слишком большой файл CPAB');
      ab=parseAB(await file.arrayBuffer());
    }
    const result=val('mode')==='music'?music(mic,ab):measure(mic,SIGNALS[val('mode')],CAL,ab);
    result.warnings.push(...(input.warnings||[]));
    if(ab?.info.some(h=>h.trimmed))result.warnings.push('На краях A/B исключены служебные пакеты.');
    if(ab){
      if(ab.a.some(ch=>peak(ch)>=.999))result.warnings.push('Пик A у полного масштаба. Проверьте исходник.');
      if(ab.b.some(ch=>peak(ch)>=.999))result.warnings.push('Пик B у полного масштаба. Проверьте перегрузку.');
    }
    const pink=result.rows.filter(r=>r.type==='pink');
    const voice=result.rows.find(r=>r.type==='music'&&r.name.includes('300'));
    if(pink.length>=2){
      result.balance={pinkLeftMinusRightDb:round(pink[0].rms-pink[1].rms),rightMinusLeftMs:result.rows[1].delay};
      el('balance').textContent='У микрофона на розовом шуме L − R = '+result.balance.pinkLeftMinusRightDb+
        ' дБ. На свипе пик R относительно L = '+result.balance.rightMinusLeftMs+' мс.';
    }else if(voice){
      const diff=pair=>round(pair[0]-pair[1]);
      result.balance={bandA:diff(voice.a),bandB:diff(voice.b)};
      el('balance').textContent='300–3500 Гц · L − R на A = '+result.balance.bandA+' дБ, на B = '+result.balance.bandB+' дБ.';
    }
    report={version:1,seat:val('seat'),profile:val('profile'),notes:val('notes'),mic:input,
      calibration:SERIAL,peakDb:round(db(peak(mic))),created:new Date().toISOString(),
      digital:ab&&{file:file.name,route:ab.mode,source:ab.source,output:ab.output,tracks:ab.info},...result};
    el('headline').textContent=label('seat')+' · '+val('profile')+' · '+report.mode;
    const path=ab?ab.mode+' · A '+ab.source+' кан. → B '+ab.output+' кан.':'Только C';
    el('caption').textContent=[path,report.seconds?'Общая часть '+report.seconds+' с · A '+report.clocks.a.ms+
      ' мс · C '+report.clocks.mic.ms+' мс':'Часы C · '+report.clocks.mic.ppm+' ppm',input.label,val('notes')].filter(Boolean).join(' · ');
    el('notice').textContent=report.warnings.join('\n');
    el('saveA').hidden=el('saveB').hidden=!ab;
    el('sweeps').hidden=report.mode==='REF';
    el('channel').replaceChildren(new Option('Все каналы','all'));
    report.rows.filter(r=>r.curve).forEach(r=>el('channel').add(new Option(r.name,r.name)));
    render();el('results').hidden=false;
    say('Анализ завершён. Сохраните отчёт.');
    el('results').scrollIntoView({behavior:'smooth'});
  }catch(e){say(e.message,true)}
  finally{busy(false)}
};
el('download').onclick=()=>save(JSON.stringify(report),name()+'.json','application/json');
el('print').onclick=()=>window.print();
for(const id of ['A','B'])el('save'+id).onclick=()=>save(wav(ab[id.toLowerCase()],true),name()+'_'+id+'.wav','audio/wav');
function render(){
  const rows=report.rows;
  const table=el('tables');
  table.replaceChildren();
  const types={sweep:'Свип',voice:'Голос',pink:'Шум',music:'RMS'};
  const title=r=>types[r.type]+' · '+r.name;
  function matrix(labels,data){
    const t=document.createElement('table');
    for(const [i,row] of [labels,...data].entries()){
      const tr=t.insertRow();
      for(const s of row){
        const cell=document.createElement(i?'td':'th');cell.textContent=s;tr.append(cell);
      }
    }
    table.append(t);
  }
  const fields=['Сигнал','C · дБFS','Пик · мс','Над паузой · дБ'];
  if(ref)fields.push('C прежний','Δ дБ','Δ мс');
  matrix(fields,rows.map((r,i)=>{
    const base=ref?.rows[i];
    const result=[title(r),r.rms,r.delay??'—',r.contrast??'—'];
    if(base)result.push(base.rms,round(r.rms-base.rms),r.curve?round(r.delay-base.delay):'—');
    return result;
  }));
  if(ab)for(const key of ['a','b']){
    matrix([key==='a'?'A · вход, дБFS':'B · выход, дБFS',...chNames.slice(0,ab[key].length)],
      rows.map(r=>[title(r),...r[key].map(x=>x<=-150?'—':x)]));
  }
  if(report.mode!=='REF')graph();
}
function graph(){
  const colors=['#006d65','#e3542b','#145cca','#81631d','#9d3692','#289335','#333c4d','#913f19'];
  const type=val('plot'),imp=type==='impulse',phase=type==='phase';
  const visible=r=>r.curve&&(val('channel')==='all'||r.name===val('channel'));
  const series=[];
  for(const take of [report,ref])if(take)for(const r of take.rows.filter(visible)){
    const points=imp?r.impulse:r.curve.map(p=>[p[0],p[phase?2:1]]);
    series.push({points,color:colors[chNames.indexOf(r.name)],dashed:take===ref,name:r.name});
  }
  const ys=series.flatMap(s=>s.points.map(p=>p[1]));
  const top=imp?Math.max(.0001,...ys.map(Math.abs)):phase?180:Math.ceil(Math.max(...ys)/5)*5+5;
  const bottom=imp||phase?-top:Math.min(top-40,Math.floor(Math.min(...ys)/5)*5);
  const x=t=>55+891*(imp?(t+40)/200:Math.log(t/20)/Math.log(1000));
  const y=a=>15+236*(top-a)/(top-bottom);
  let svg='<svg viewBox="0 0 980 286" role="img" aria-label="Отклик каналов" font-size="13" fill="#45606a">';
  for(const t of imp?[-40,0,40,80,120,160]:[20,50,100,200,500,1000,2000,5000,10000,20000]){
    svg+='<path stroke="#e2e8e6" d="M'+x(t)+' 15v236"/><text text-anchor="middle" x="'+x(t)+'" y="273">'+t+'</text>';
  }
  for(let j=0;j<=4;j++){
    const v=bottom+(top-bottom)*j/4;
    svg+='<path stroke="#dce4df" d="M55 '+y(v)+'h891"/><text x="49" y="'+(y(v)+4)+'" text-anchor="end">'+
      (imp?Number(v.toPrecision(2)):round(v))+'</text>';
  }
  for(const s of series){
    svg+='<polyline fill="none" stroke-width="1.7" stroke="'+s.color+'" '+(s.dashed?'stroke-dasharray="5 4" ':'')+
      'points="'+s.points.map(([t,v])=>round(x(t))+','+round(y(v))).join(' ')+'"/>';
  }
  el('graph').innerHTML=svg+'</svg>';
  el('legend').innerHTML=series.filter(s=>!s.dashed).map(s=>'<span style="color:'+s.color+'">'+s.name+'</span>').join('')+
    (imp?'Время, мс':'Частота, Гц');
  el('baseline').textContent=ref?'Пунктир · '+ref.seat+' / '+ref.profile+'. Разница в таблице = текущий дубль минус прежний.':'';
}
el('plot').onchange=el('channel').onchange=graph;
el('compare').onchange=async()=>{
  const file=el('compare').files[0];ref=null;
  const current=report;
  try{
    if(file){
      requireOk(file.size<4000000,'Слишком большой JSON');
      const obj=JSON.parse(await file.text());
      if(current!==report)return;
      requireOk(obj.version===1&&obj.mode===report.mode&&obj.calibration===SERIAL&&obj.rows.length===report.rows.length&&
        report.rows.every((r,i)=>{
          const row=obj.rows[i];
          return row.name===r.name&&row.type===r.type&&Number.isFinite(row.rms)&&
            (r.curve?Number.isFinite(row.delay)&&['impulse','curve'].every(k=>Array.isArray(row[k])&&row[k].length===r[k].length&&
              row[k].every((p,j)=>Array.isArray(p)&&p.length===r[k][j].length&&p[0]===r[k][j][0]&&p.every(Number.isFinite))):!row.curve);
        }),'Нужен отчёт для того же сигнала и микрофона.');
      ref=obj;
    }
    say('Сравнение дублей в таблице C.');
  }catch(e){say(e.message,true)}
  if(report===current)render();
};
