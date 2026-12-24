'use strict';
// USB control of Polaris HakiOS. Always select a known serial, never the first device.
const fs=require('node:fs'),path=require('node:path'),cp=require('node:child_process');
const assert=require('node:assert/strict'),{query}=require('./probe-adb-servers.cjs');
const ROOT=__dirname,FB=path.join(ROOT,'tools/platform-tools/fastboot.exe');
const LOADER='xnuloader',PORTS=[5037,5039,5047];
const sleep=ms=>new Promise(resolve=>setTimeout(resolve,ms));
function run(serial,args,{timeout=5000}={}){
 const r=cp.spawnSync(FB,[...(serial?['-s',serial]:[]),...args],{windowsHide:true,encoding:'utf8',timeout,maxBuffer:1024**2});
 if(r.error||r.status!==0)throw Error('USB '+args.join(' ')+': '+String(r.error||r.stderr||r.stdout).trim());
 return r.stdout+r.stderr;
}
function value(serial,key){
 const result=run(serial,['getvar',key]);
 const line=result.split(/\r?\n/).find(s=>s.startsWith(key+':'));
 assert(line,'Missing USB field '+key);return line.slice(key.length+1).trim();
}
async function state(){
 const listed=run(null,['devices']).split(/\r?\n/).map(l=>l.match(/^(\S+)\s+fastboot\b/)).filter(Boolean);
 assert(listed.length<=1,'Please connect only one phone');
 if(listed.length){
  const serial=listed[0][1],product=value(serial,'product');
  if(serial===LOADER&&product==='xnuloader'){
   let control='unavailable';try{control=value(LOADER,'usb-control');}catch{}
   return {mode:'hakios',usb_control:control};
  }
  assert(product==='polaris','Wrong bootloader product');return {mode:'fastboot'};
 }
 const replies=await Promise.all(PORTS.map(async port=>({port,reply:await query(port,'host:devices-l')})));
 const found=new Map();
 for(const {port,reply} of replies){
  if(!reply.startsWith('OKAY: '))continue;
  for(const line of reply.slice(6).split(/\r?\n/)){
   const match=line.match(/^(\S+)\s+(recovery|device|offline|unauthorized)\b/);
   if(match)found.set(match[1],{port,serial:match[1],mode:match[2],line});
  }
 }
 assert(found.size<=1,'Please connect only one phone');
 for(const device of found.values())if(device.mode==='recovery'){
  const probe=cp.spawnSync(path.join(ROOT,'tools/platform-tools/adb.exe'),['-P',String(device.port),'-s',device.serial,'shell','getprop ro.product.device'],{windowsHide:true,timeout:5000,encoding:'utf8'});
  assert(!probe.error&&probe.status===0&&probe.stdout.trim()==='polaris','Wrong or unavailable Recovery product');
  return {mode:'recovery',adb_port:device.port};
 }
 return {mode:'disconnected'};
}
async function waitFor(mode,seconds=45,{requireDeparture=false}={}){
 const end=Date.now()+seconds*1000;
 let departed=!requireDeparture,lastError='';
 while(Date.now()<end){
  try{const current=await state();if(current.mode!==mode)departed=true;if(departed&&current.mode===mode)return current;}
  catch(error){
   // Windows can time out enumerating USB while the bootloader driver detaches.
   // Retry observations only; never replay the acknowledged reboot request.
   if(!/ETIMEDOUT|not found|no devices|device disconnected/i.test(error.message))throw error;
   lastError=error.message;
  }
  await sleep(500);
 }
 throw Error('Phone did not enumerate as '+mode+' within '+seconds+' seconds'+(lastError?'; '+lastError:''));
}
function captureLog(destination){
 destination=path.resolve(destination);assert(!fs.existsSync(destination),'Destination already exists');
 fs.mkdirSync(path.dirname(destination),{recursive:true});
 const dir=fs.mkdtempSync(path.join(path.dirname(destination),'.usb-log-')),temporary=path.join(dir,'log');
 try{
  run(LOADER,['oem','log']);run(LOADER,['get_staged',temporary],{timeout:15000});
  const raw=fs.readFileSync(temporary);assert(raw.length>0&&raw.length<=4*1024**2,'Invalid log length');
  // Preserve the exact bytes returned by the device, including ring boundaries.
  fs.linkSync(temporary,destination);return {file:destination,bytes:raw.length};
 }finally{fs.rmSync(dir,{recursive:true,force:true});}
}
async function reboot(target){
 assert(['system','fastboot','recovery'].includes(target),'Target must be system, fastboot, or recovery');
 const current=await state();
 assert(current.mode==='hakios','Reboot requires the running HakiOS USB channel; current mode: '+current.mode);
 assert(current.usb_control==='1','This boot lacks USB control 1; boot usb-control.img first');
 run(LOADER,target==='system'?['reboot']:['oem','reboot',target==='fastboot'?'bootloader':'recovery']);
 // OKAY only acknowledges the request. Report success after actual enumeration.
 const observed=await waitFor(target==='system'?'hakios':target,90,{requireDeparture:target==='system'});
 return {requested:target,observed,verified:true};
}
async function main(args){
 const [command,arg]=args;
 assert(['status','log','reboot'].includes(command)&&args.length<3&&
  (command==='status'?args.length===1:command==='reboot'?args.length===2:args.length<=2),
  'Usage: node usb-control.cjs status | log [new-file.log] | reboot system|fastboot|recovery');
 const base=path.join(ROOT,'USB-Work');fs.mkdirSync(base,{recursive:true});
 const lock=path.join(base,'host.lock');let fd;
 try{
  fd=fs.openSync(lock,'wx');let result;
  if(command==='status')result=await state();
  else if(command==='reboot')result=await reboot(arg);
  else{
   assert((await state()).mode==='hakios','HakiOS USB channel required');
   result=captureLog(arg||path.join(ROOT,'USB-Logs',new Date().toISOString().replace(/[:.]/g,'-')+'.log'));
  }
  console.log(JSON.stringify(result,null,2));
 }finally{if(fd!==undefined){fs.closeSync(fd);fs.unlinkSync(lock);}}
}
module.exports={state,waitFor,captureLog,reboot,value,run};
if(require.main===module)main(process.argv.slice(2)).catch(e=>{console.error(e.message);process.exitCode=1;});
