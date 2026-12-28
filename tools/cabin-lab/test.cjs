// Run from the repo root after building the signals. Only test fixtures in build/.
const fs=require('node:fs'),assert=require('node:assert/strict');
const dir='build/cabin-test/';
const {readWave,parseAB,measure,music,wav,SR,planes,mix}=new Function(
  fs.readFileSync('tools/cabin-lab/dsp.js','utf8')+
  '\nreturn {readWave,parseAB,measure,music,wav,SR,planes,mix}')();
const signals=JSON.parse(fs.readFileSync(dir+'kit/Signals/signals.json'));
function fixture(data){
  const n=data.length;
  const chunks=[Buffer.from('CPAB0001')];
  for(const id of [1,3]){
    const route=id===3?1:({2:1,6:2,8:3})[n];
    const inputs=id===1&&n===6?[2,0,1,4,5,3].map(c=>data[c]):data;
    for(let j=0,seq=0;j<data[0].length;j+=512,seq++){
      const len=Math.min(512,data[0].length-j);
      const block=Buffer.alloc(32+n*len*4);
      [id,n,SR,len,Math.floor(1000*j/SR),seq,0,route].forEach((v,k)=>block.writeUInt32LE(v,k*4));
      const y=id===3?new Int32Array(block.buffer,32):new Float32Array(block.buffer,32);
      for(let t=0;t<len;t++)for(let c=0;c<n;c++)y[t*n+c]=inputs[c][j+t]*(id===3?2**30:1);
      chunks.push(block);
    }
  }
  chunks.push(Buffer.from('CPABDONE'));
  return Buffer.concat(chunks).buffer;
}
for(const meta of Object.values(signals)){
  const xs=readWave(fs.readFileSync(dir+'kit/Signals/Cabin-'+meta.name+'.wav').buffer);
  const drift=1.000080;
  const mic=new Float32Array(meta.frames+SR);
  xs.forEach((x,c)=>{
    const delay=SR/3+c*SR/1000;
    for(let j=delay;j<mic.length;j++){
      const pos=(j-delay)/drift,i=Math.floor(pos);
      if(i+1>=x.length)break;
      mic[j]+=.3*(x[i]+(pos-i)*(x[i+1]-x[i]));
    }
  });
  const buf=fixture(xs),ab=parseAB(buf),cal=[[20,0],[20000,0]];
  const r=measure(mic,meta,cal,ab);
  console.log(r.mode,r.clocks.mic.ppm,r.rows.filter(x=>x.type==='sweep').map(x=>x.delay),r.warnings);
  assert.equal(r.warnings.length,0);
  assert.ok(Math.abs(r.clocks.mic.ppm-80)<4);
  xs.forEach((_,c)=>{
    const row=r.rows[c];
    assert.ok(Math.abs(row.delay-c)<.15);
    assert.ok(Math.abs(row.a[c]-row.b[c]-20*Math.log10(2))<.02);
    assert.ok(Math.abs(row.curve[Math.floor(row.curve.length/2)][1]-20*Math.log10(.3))<.35);
  });
  assert.throws(()=>measure(mic,meta,cal,{...ab,source:0}),/На входе/);
  assert.throws(()=>parseAB(buf.slice(0,-8)),/CPAB/);
  if(xs.length===2){
    fs.writeFileSync(dir+'fixture.wav',Buffer.from(wav([mic])));
    fs.writeFileSync(dir+'fixture.cpab',Buffer.from(buf));
    const other=mix(xs),rec=new Float32Array(other.length+SR);
    rec.set(other,SR/2);
    const ref=music(rec,ab);
    console.log('REF',ref.clocks);
    assert.equal(ref.clocks.mic.ms,500);
    assert.throws(()=>music(new Float32Array(rec.length),ab),/корреляции/);
    assert.throws(()=>measure(new Float32Array(mic.length),meta,cal,ab),/метка/);
    mic[0]=1;
    assert.throws(()=>measure(mic,meta,cal,ab),/Перегрузка/);
  }
  new DataView(buf).setUint32(8+32+xs.length*512*4+24,1,true);
  assert.throws(()=>parseAB(buf),/потеря/);
}
