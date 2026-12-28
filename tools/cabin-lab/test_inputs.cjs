// Model one-time permissions, picker-only grants and changing device IDs.
const fs=require('node:fs'), assert=require('node:assert/strict');
const ui=fs.readFileSync('tools/cabin-lab/ui.js','utf8');
const functions=ui.slice(ui.indexOf('const isDayton='),ui.indexOf("el('permission').onclick"));
const make=new Function('navigator','el','requireOk','SR',functions+
  '\nreturn {isDayton,openSelected,listInputs,closeTracks}');
async function test(pickerOnly,wrongDevice){
  const label='iMM-6C (0d8c:0147)';
  const live=new Set();
  let grants=0,selected;
  const mediaDevices={
    async enumerateDevices(){
      assert.ok(live.size>0);
      return pickerOnly?[]:[{label,kind:'audioinput',deviceId:'id'+grants}];
    },
    async getUserMedia({audio}){
      if(!audio.deviceId)grants++;
      else assert.equal(audio.deviceId.exact,'id'+grants);
      const usb=pickerOnly||audio.deviceId;
      const track={label:usb&&!(wrongDevice&&grants>1)?label:'MacBook Microphone',
        readyState:'live',getSettings:()=>({deviceId:usb?'id'+grants:'mac'}),
        stop(){this.readyState='ended';live.delete(this)}};
      live.add(track);
      return {getAudioTracks:()=>[track],getTracks:()=>[track]};
    }
  };
  const api=make({mediaDevices},()=>({selectedOptions:[selected]}),assert.ok,48000);
  const probe=await mediaDevices.getUserMedia({audio:true});
  const target=(await api.listInputs(probe)).find(d=>api.isDayton(d.label));
  selected={textContent:target.label,value:target.deviceId};
  api.closeTracks(probe);
  assert.equal(live.size,0);
  if(wrongDevice)await assert.rejects(api.openSelected(),/другой вход/);
  else{
    const rec=await api.openSelected();
    assert.equal(rec.getAudioTracks()[0].label,label);
    assert.equal(live.size,1);
    api.closeTracks(rec);
  }
  assert.equal(live.size,0);
}
Promise.all([test(true,false),test(false,false),test(true,true),test(false,true)])
  .then(()=>console.log('USB discovery and selection tests passed'));
