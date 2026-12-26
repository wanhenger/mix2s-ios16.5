'use strict';
const fs=require('node:fs'),path=require('node:path'),cp=require('node:child_process'),net=require('node:net'),crypto=require('node:crypto'),readline=require('node:readline/promises'),assert=require('node:assert/strict');
const C=require('./full-install-core-charging.cjs');
const pause=ms=>new Promise(r=>setTimeout(r,ms));
async function hashFile(p){const h=crypto.createHash('sha256');for await(const b of fs.createReadStream(p))h.update(b);return h.digest('hex');}
async function hashPrefix(p,bytes){const h=crypto.createHash('sha256');for await(const b of fs.createReadStream(p,{start:0,end:bytes-1}))h.update(b);return h.digest('hex');}
function durableFile(p,bytes,exclusive=false){const fd=fs.openSync(p,exclusive?'wx':'w');try{fs.writeFileSync(fd,bytes);fs.fsyncSync(fd);}finally{fs.closeSync(fd);}}
function contained(root,relative){assert(typeof relative==='string'&&!path.isAbsolute(relative)&&!relative.split(/[\\/]/).includes('..'),'Invalid package path');const p=path.resolve(root,relative);assert(p.startsWith(path.resolve(root)+path.sep),'Path escapes package');return p;}
function validateManifest(m){
 assert(m.release==='HakiOS-MIX2S-20261224-Full'&&m.camera_profile_version==='current-runtime','Wrong daily feature profile');
 assert(m.format===1&&m.device==='polaris'&&m.block_size===4096&&m.data_offset===C.DATA_OFFSET,'Wrong device/layout manifest');
 assert(m.version==='Settings-20261224'&&m.kernel_version==='set24d'&&m.per_device_rtc_required===true&&m.diagnostics_enabled===false&&m.per_device_mac_required===true&&m.user_data_included===false,'Unexpected release profile');
 assert(m.allocation==='all-os-data'&&m.images.length===4&&m.data_images.length===0&&m.formatter,'Invalid automatic allocation profile');
 for(let i=0;i<3;i++){
  const e=m.images[i];assert(e.name===['system','os','app'][i]&&e.offset===[0,10*C.GIB,14*C.GIB][i]);
  assert(e.slot_bytes===[10*C.GIB,4*C.GIB,C.GIB][i]&&e.bytes>0&&e.bytes%C.BS===0&&e.bytes<=e.slot_bytes&&e.offset+e.bytes<=m.data_offset,'Image crosses slot/Data boundary');
 }
 const tools=m.images[3];assert(tools.name==='offline-tools'&&tools.offset===8*C.GIB&&tools.slot_bytes===2*C.GIB&&tools.bytes>4096&&tools.bytes%C.BS===0&&tools.bytes<=tools.slot_bytes);
 assert(m.images[0].bytes<=tools.offset&&tools.offset+tools.bytes<=m.images[1].offset,'Offline tools overlap APFS');
 assert(m.per_device_sensor_registry_required===true&&m.boot.sensor_personalization_required===true&&m.offline_tools_included===true);
 assert(m.boot.bytes>0&&m.boot.bytes<=64*1024**2&&m.boot.mac_marker==='XX:XX:XX:XX:XX:XX');
 assert(m.boot.sha256==='04d5f45a17832a6a50b970684559d51ad7db8c18dea13c14887e3f32663d11a5','原版启动模板不符');
 assert(m.boot.kernel_sha256==='646f31c16bad9efb87c0a806744c3ce9d2275bc1f0c2d6467a736ee847ef1096');
 assert(m.boot.loader_sha256==='f5c65d29112ce9077db0555baa08ef1a6df1f2e2b28fe85342de61f4fa1081ce');
 const sizes=new Set();for(const d of m.data_images){assert(!sizes.has(d.gib)&&d.partition_bytes===d.gib*C.GIB&&d.data_offset===C.DATA_OFFSET&&d.data_bytes===(d.gib-15)*C.GIB);sizes.add(d.gib);}
 assert(sizes.size===0);
 for(const e of [...m.images,m.boot,m.recovery,m.formatter])assert(/^[0-9a-f]{64}$/.test(e.sha256)&&Number.isSafeInteger(e.bytes)&&e.bytes>0);
}
function existingData(header,partitionBytes){
 assert(header.length===C.BS,'Short Data header read');
 assert(['HX','H+'].includes(header.toString('ascii',1024,1026)),'Existing darwin has no valid Data; refuse automatic formatting');
 assert(header.readUInt32BE(1064)===C.BS&&header.readUInt32BE(1068)*C.BS+C.DATA_OFFSET===partitionBytes,'Existing Data geometry differs; migration required');
 return C.sha(header);
}
function assertWriteRange(purpose,offset,bytes,state){
 assert(Number.isSafeInteger(offset)&&Number.isSafeInteger(bytes)&&offset%C.BS===0&&bytes>0&&bytes%C.BS===0,'Unaligned write');
 assert(offset+bytes<=state.partitionBytes,'Write exceeds darwin');
 if(purpose==='system')assert(state.images.some(e=>offset>=e.offset&&offset+bytes<=e.offset+e.bytes),'System write outside manifest image');
 else {assert(purpose==='data'&&state.fresh&&state.wipeApproved&&state.gptVerified,'Data initialization requires explicit fresh-install state');assert(offset>=C.DATA_OFFSET,'Data write overlaps system');}
}
function adbQuery(port,cmd){return new Promise(resolve=>{
 const sock=net.connect({host:'127.0.0.1',port});let bytes=Buffer.alloc(0),finished=false;
 const done=x=>{if(finished)return;finished=true;sock.destroy();resolve(x);};sock.setTimeout(1200,()=>done(''));
 sock.on('error',()=>done(''));sock.on('connect',()=>sock.write(cmd.length.toString(16).padStart(4,'0')+cmd));
 sock.on('data',b=>{bytes=Buffer.concat([bytes,b]);if(bytes.length>=8){const n=parseInt(bytes.subarray(4,8).toString(),16);if(Number.isFinite(n)&&bytes.length>=8+n)done(bytes.subarray(0,4).toString()==='OKAY'?bytes.subarray(8,8+n).toString():'');}});
});}
function listedPhones(adbReplies,fastbootText=''){
 // Different ADB servers can report one phone. Within a single server, keep
 // duplicate transports distinct from a second server reporting the same phone.
 const found=new Map();
 for(const {port,text} of adbReplies){
  const rows=text.split(/\r?\n/).filter(line=>line.trim());
  assert(rows.length<=1,'检测到多台手机，请只连接一台');
  if(!rows.length)continue;
  const m=rows[0].match(/^(\S+)\s+(\S+)/);
  assert(m,'无法识别 ADB 设备列表');
  if(found.get(m[1])?.state!=='recovery')found.set(m[1],{serial:m[1],state:m[2],port});
 }
 const devices=[...found.values()];
 for(const line of fastbootText.split(/\r?\n/)){
  const m=line.match(/^(\S+)\s+fastboot\b/);
  if(m)devices.push({serial:m[1],state:'fastboot'});
 }
 return devices;
}
class Installer {
 constructor(root,options={}){this.root=path.resolve(root);this.sessionRoot=path.resolve(options.sessionRoot||path.join(root,'sessions'));this.manifest=JSON.parse(fs.readFileSync(path.join(root,'manifest.json')));validateManifest(this.manifest);this.adb=path.join(root,'tools/platform-tools/adb.exe');this.fastboot=path.join(root,'tools/platform-tools/fastboot.exe');this.serial=null;this.port=null;this.session=null;this.state=null;this.writesStarted=false;this.prompt=options.prompt;}
 local(e){return contained(this.root,e.file);}
 command(file,args,{timeout=30000,maxBuffer=4*1024**2}={}){
  const r=cp.spawnSync(file,args,{windowsHide:true,timeout,maxBuffer});
  if(r.error||r.status!==0)throw Error((r.error?.message||(r.stderr||'').toString()||`ADB/USB command failed (exit=${r.status}, signal=${r.signal||'none'})`).trim());return r.stdout;
 }
 fb(args,{timeout=30000}={}){
  const r=cp.spawnSync(this.fastboot,['-s',this.serial,...args],{windowsHide:true,timeout,maxBuffer:8*1024**2});
  const out=(r.stdout||'').toString()+(r.stderr||'').toString();if(r.error||r.status!==0)throw Error(r.error?.message||out||'Fastboot 失败');return out;
 }
 async devices(){
  const replies=await this.adbListings();
  const r=cp.spawnSync(this.fastboot,['devices'],{windowsHide:true,timeout:3000,encoding:'utf8'});
  return listedPhones(replies,r.status===0?r.stdout||'':'');
 }
 async waitState(state){
  for(let i=0;i<45;i++){
   const devices=await this.devices();assert(devices.length<=1,'检测到多台手机，请只连接一台');
   const d=devices.find(x=>x.serial===this.serial&&x.state===state);if(d){if(d.port)this.port=d.port;return;}
   await pause(1000);
  }throw Error('等待 '+state+' 超时，请保持 USB 连接后重试只读检查');
 }
 async adbListings(){
  return Promise.all([5037,5039,5047].map(async port=>({port,text:await adbQuery(port,'host:devices-l')})));
 }
 async recoveryDevices(){
  return listedPhones(await this.adbListings());
 }
 async adbCall(args,{retry=true,maxBuffer=4*1024**2,timeout=30000}={}){
  let message='Recovery 未连接';
  for(let i=0;i<(retry?30:1);i++){
   const devices=await this.recoveryDevices();assert(devices.length<=1,'连接状态改变：请只连接一台手机');
   const d=devices.find(x=>x.serial===this.serial&&x.state==='recovery');
   if(d){this.port=d.port;try{return this.command(this.adb,['-P',String(this.port),'-s',this.serial,...args],{maxBuffer,timeout});}catch(e){message=e.message;
    const safeRead=args[0]==='push'||args[0]==='exec-out'||(args[0]==='shell'&&/^(getprop |readlink |blockdev |cat |sha256sum |dd if=)/.test(args[1])&&!args[1].includes(' of='));
    if(!/not found|offline|closed|no devices|timedout|timeout|connection reset|cannot connect|daemon still not running|10060/i.test(message)&&!(safeRead&&/^ADB\/USB command failed/.test(message)))throw e;
   }}
   if(retry)await pause(500);
  }throw Error(message);
 }
 async shell(s,options={}){
  const size=s.match(/^stat -c %s (\/[-a-zA-Z0-9_./]+)$/);if(size)s='wc -c < '+size[1];
  return (await this.adbCall(['shell',s],options)).toString().replace(/\r+\n/g,'\n').trim();
 }
 async readDeviceSerial(){
  const serial=C.validSerial(await this.shell('getprop ro.serialno')||await this.shell('getprop ro.boot.serialno'));
  assert(serial===this.serial,'Recovery 手机序列号与 USB 设备不符，已停止');
  return serial;
 }
 async personalizedBoot(mac,calibration){
  const serial=await this.readDeviceSerial();
  const spec=this.manifest.boot;
  return C.personalizeBoot(fs.readFileSync(this.local(spec)),spec,mac,calibration,this.targetSensors,serial,this.serialLoader);
 }
 async verifyFiles(){
  console.log('正在校验完整镜像，请稍候……');
  this.serialLoader=fs.readFileSync(path.join(__dirname,'../payloads/loader.efi'));
  C.verifySerialLoader(this.serialLoader);
  for(const e of [...this.manifest.images,this.manifest.boot,this.manifest.recovery,this.manifest.formatter]){
   const p=this.local(e);assert(fs.statSync(p).size===e.bytes,'文件大小不符：'+e.file);assert(await hashFile(p)===e.sha256,'文件校验失败：'+e.file);
  }
  for(const d of this.manifest.data_images)C.sparseExtents(fs.readFileSync(this.local(d)),d);
  C.bootTemplate(fs.readFileSync(this.local(this.manifest.boot)),this.manifest.boot);
  for(const e of this.manifest.images.filter(e=>e.name!=='offline-tools')){const fd=fs.openSync(this.local(e),'r'),b=Buffer.alloc(C.BS);try{assert(fs.readSync(fd,b,0,b.length,0)===b.length);}finally{fs.closeSync(fd);}assert(b.toString('ascii',32,36)==='NXSB'&&b.readUInt32LE(36)===C.BS&&Number(b.readBigUInt64LE(40))*C.BS===e.bytes,'APFS 镜像结构不符');}
  const tools=fs.readFileSync(this.local(this.manifest.images[3]));assert(tools.subarray(0,8).toString()==='HAKTOOL1');const length=Number(tools.readBigUInt64LE(8));assert(length>0&&length<=256*1024**2&&4096+length<=tools.length&&C.sha(tools.subarray(4096,4096+length))===tools.subarray(16,48).toString('hex'),'离线工具归档损坏');
  console.log('镜像校验通过。');
 }
 async connect(expectedSerial){
  let devices=await this.devices();if(!devices.length){this.command(this.adb,['-P','5037','start-server']);devices=await this.devices();}
  assert(devices.length===1,'请只连接一台已解锁的 MIX 2S，并进入 Fastboot');
  const d=devices[0];this.serial=C.validSerial(d.serial);
  if(expectedSerial!==undefined)assert(this.serial===expectedSerial,'连接的不是原安装手机');
  assert(['fastboot','recovery'].includes(d.state),'请将手机进入 Fastboot 或包内 TWRP');
  if(d.state==='recovery'){
   this.port=d.port;assert(await this.shell('getprop ro.product.device')==='polaris','机型不是 MIX 2S / polaris');
   await this.readDeviceSerial();
   await this.adbCall(['reboot','bootloader'],{retry:false});await this.waitState('fastboot');
  }
  assert(/\bproduct:\s*polaris\b/.test(this.fb(['getvar','product'])),'机型不是 MIX 2S / polaris');
  const board=this.fb(['getvar','serialno']).match(/^serialno:\s*(\S+)/m);
  assert(board&&board[1]===this.serial,'Fastboot 手机序列号与 USB 设备不符，已停止');
  assert(/Device unlocked:\s*true/i.test(this.fb(['oem','device-info'])),'Bootloader 未解锁，请先自行完成小米官方解锁');
  assert(/partition-size:boot:\s*0x0*4000000\b/i.test(this.fb(['getvar','partition-size:boot'])),'boot 分区大小不是 64 MiB');
  console.log('机型和解锁状态通过，临时启动安装 Recovery……');
  this.fb(['boot',this.local(this.manifest.recovery)],{timeout:60000});await this.waitState('recovery');
  assert(await this.shell('getprop ro.product.device')==='polaris','Recovery 机型不符');
  await this.readDeviceSerial();
  assert(/uid=0\(root\)/.test(await this.shell('id')),'需要 Root Recovery');
  await this.shell('if [ ! -c /dev/null ]; then rm /dev/null; mknod /dev/null c 1 3; chmod 666 /dev/null; fi');
  assert(await this.shell('blockdev --getss /dev/block/sda')==='4096','UFS 逻辑扇区不是 4096 字节');
 }
 async readAt(device,offset,bytes){
  assert(/^\/dev\/block\/(?:sda|sda\d+|sde45|by-name\/(?:darwin|boot|userdata))$/.test(device),'不允许的读取设备');
  assert(offset%C.BS===0&&bytes%C.BS===0&&bytes>0&&bytes<=64*1024**2);
  const b=await this.adbCall(['exec-out',`dd if=${device} bs=4096 skip=${offset/C.BS} count=${bytes/C.BS} 2>/dev/null`],{maxBuffer:bytes+4096,timeout:60000});assert(b.length===bytes,'设备读取长度不足');return b;
 }
 async inspect(){
  const diskBytes=Number(await this.shell('blockdev --getsize64 /dev/block/sda'));
  assert(Number.isSafeInteger(diskBytes)&&diskBytes%C.BS===0);
  const head=await this.readAt('/dev/block/sda',0,8*C.BS),tail=await this.readAt('/dev/block/sda',diskBytes-8*C.BS,8*C.BS);
  const gpt=C.parseGpt(head,tail,diskBytes),darwin=gpt.entries.find(e=>e.name==='darwin');
  const userdata=gpt.entries.find(e=>e.name==='userdata');assert(userdata||darwin,'没有找到可识别的数据区');
  if(userdata)assert(await this.shell('readlink -f /dev/block/by-name/userdata')==='/dev/block/sda'+(userdata.index+1),'userdata 映射与 GPT 不符');
  if(darwin){
   assert(darwin.type.equals(C.APFS)&&darwin.bytes>=20*C.GIB,'已有 darwin 的类型/容量不符');
   assert(await this.shell('readlink -f /dev/block/by-name/darwin')==='/dev/block/sda'+(darwin.index+1),'darwin 映射与 GPT 不符');
   assert(Number(await this.shell('blockdev --getsize64 /dev/block/by-name/darwin'))===darwin.bytes,'darwin 容量与 GPT 不符');
   existingData(await this.readAt('/dev/block/by-name/darwin',C.DATA_OFFSET,C.BS),darwin.bytes);
  }
  return {gpt,darwin,userdata,plan:C.planAll(gpt)};
 }
 async factoryMac(gpt){
  const p=gpt.entries.find(e=>e.name==='persist');assert(p,'缺少 persist，无法读取本机无线地址');
  const device='/dev/block/sda'+(p.index+1);
  assert(await this.shell('readlink -f /dev/block/by-name/persist')===device,'persist 映射与 GPT 不符');
  const mounts=await this.shell('cat /proc/mounts');let directory;
  for(const line of mounts.split('\n')){const v=line.split(' ');if(v[0]===device||v[0]==='/dev/block/by-name/persist')directory=v[1];}
  let created=false;
  if(!directory){directory='/tmp/hakios-share-persist';await this.shell(`mkdir -p ${directory}; mount -t ext4 -o ro,noload ${device} ${directory}`,{retry:false});created=true;}
  assert(/^\/[\w/-]+$/.test(directory),'不支持的 persist 挂载路径');
  try{this.targetSensors=await this.sensorRegistry(directory);return C.parseMacFile(await this.adbCall(['exec-out','cat '+directory+'/wlan_mac.bin']));}
  finally{if(created)await this.shell('umount '+directory,{retry:false});}
 }
 async sensorRegistry(directory){
  const base=directory+'/sensors/registry',list=await this.shell('find '+base+' -type f');
  const paths=list.split('\n').filter(Boolean).sort();assert(paths.length>0&&paths.length<=350,'无法读取目标传感器 registry，未开始刷写');
  const files=[];let total=0;for(const full of paths){assert(full.startsWith(base+'/'),'Unexpected registry path');const relative=full.slice(base.length+1);assert(/^[-a-zA-Z0-9_./]+$/.test(relative)&&!relative.split('/').some(n=>n==='..'||!n));
   const size=Number(await this.shell('stat -c %s '+full));assert(Number.isSafeInteger(size)&&size>=0&&size<=262144&&total+size<=768*1024,'Registry size exceeds safe bounds');
   const data=await this.adbCall(['exec-out','cat '+full]);assert(data.length===size,'Short sensor registry read');total+=size;files.push({path:relative,data:data.toString('base64')});
  }return files;
 }
 async calibrateRtc(){
  const samples=[];
  for(let i=0;i<7;i++){
   const start=Date.now()/1000;
   const text=await this.shell('cat /sys/class/rtc/rtc0/since_epoch');
   const end=Date.now()/1000,rtc=Number(text);
   assert(/^\d+$/.test(text)&&Number.isInteger(rtc)&&rtc>0&&rtc<=0xffffffff,'无法读取目标手机 RTC，未开始刷写');
   assert(start>=1704067200&&end<4102444800&&end>=start&&end-start<2,'电脑时间或 RTC 读取延迟异常，请校准电脑时间后重试');
   samples.push({rtc,utc:Math.round((start+end)/2),roundtrip:end-start,offset:Math.round((start+end)/2-rtc)});
  }
  assert(Math.max(...samples.map(s=>s.offset))-Math.min(...samples.map(s=>s.offset))<=2,'RTC 采样不一致，未开始刷写');
  const best=samples.reduce((a,b)=>a.roundtrip<b.roundtrip?a:b);
  return {rtc:best.rtc,utc:best.utc,source:'target-rtc-and-host-utc',hardware_counter_written:false};
 }
 async unmountTargets(info){
  const targets=new Set(['/data','/sdcard','/storage/emulated']);
  const devs=new Set(info.plan.erasedPartitions.flatMap(e=>['/dev/block/by-name/'+e.name,'/dev/block/sda'+(e.index+1)]));
  if(info.darwin){devs.add('/dev/block/by-name/darwin');devs.add('/dev/block/sda'+(info.darwin.index+1));}
  for(const line of (await this.shell('cat /proc/mounts')).split('\n')){
   const v=line.split(' ');if(devs.has(v[0])||targets.has(v[1])){assert(/^\/[\w/.-]+$/.test(v[1]),'挂载点路径不支持');await this.shell('umount '+v[1],{retry:false});}
  }
  for(const line of (await this.shell('cat /proc/mounts')).split('\n')){const v=line.split(' ');assert(!devs.has(v[0])&&!targets.has(v[1]),'请在 TWRP 取消挂载 Data/USB 存储后重试');}
 }
 async identity(){
  assert(await this.shell('getprop ro.product.device')==='polaris','设备身份变化');
  assert(await this.readDeviceSerial()===this.state.serial,'设备序列号已变化');
  assert(Number(await this.shell('blockdev --getsize64 /dev/block/sda'))===this.state.diskBytes,'UFS 容量变化');
  if(this.state.gptVerified){
   assert(await this.shell('readlink -f /dev/block/by-name/darwin')===this.state.darwinDevice,'darwin 设备变化');
   assert(Number(await this.shell('blockdev --getsize64 /dev/block/by-name/darwin'))===this.state.partitionBytes,'darwin 大小变化');
   const mounts=await this.shell('cat /proc/mounts');
   assert(!mounts.split('\n').some(l=>[this.state.darwinDevice,'/dev/block/by-name/darwin'].includes(l.split(' ')[0])),'darwin 正被挂载，拒绝写入');
  }
 }
 save(phase,extra={}){if(!this.session)return;this.state.phase=phase;Object.assign(this.state,extra);const temp=path.join(this.session,'state.json.tmp');durableFile(temp,JSON.stringify(this.state,null,2)+'\n');fs.renameSync(temp,path.join(this.session,'state.json'));}
 async stage(buffer,name='stage.bin'){
  const local=path.join(this.session,name),remote='/tmp/hakios-share-'+name;assert(/^[\w.-]+$/.test(name));fs.writeFileSync(local,buffer);
  await this.adbCall(['push',local,remote],{retry:true,timeout:120000});
  assert((await this.shell('sha256sum '+remote)).split(/\s+/)[0]===C.sha(buffer),'USB 暂存文件校验失败');return remote;
 }
 async applyGpt(info,plan){
  assert(this.state.fresh&&this.state.wipeApproved&&!this.state.gptVerified,'没有首次分区授权状态');
  const now=await this.inspect();assert(C.sha(now.gpt.head)===plan.originalHeadSha256&&C.sha(now.gpt.tail)===plan.originalTailSha256,'分区表在确认后发生变化');
  await this.identity();
  const head=await this.stage(plan.head,'gpt-head.new'),tail=await this.stage(plan.tail,'gpt-tail.new');
  const blocks=Math.ceil(info.gpt.ph.count*128/C.BS);
  const ops=[{file:head,skip:info.gpt.ph.entriesLba,seek:info.gpt.ph.entriesLba,count:blocks},
   {file:head,skip:1,seek:1,count:1},
   {file:tail,skip:info.gpt.bh.entriesLba-(info.gpt.disk-8),seek:info.gpt.bh.entriesLba,count:blocks},
   {file:tail,skip:7,seek:info.gpt.disk-1,count:1}];
  this.save('writing-gpt');this.writesStarted=true;
  for(const op of ops){
   await this.identity();
   assert(!(await this.shell('cat /proc/mounts')).split('\n').some(l=>{const v=l.split(' ');return this.state.erasedDevices.includes(v[0])||v[1]==='/data';}),'待清空分区在分区前重新挂载，已停止');
   await this.shell(`dd if=${op.file} of=/dev/block/sda bs=4096 skip=${op.skip} seek=${op.seek} count=${op.count} conv=notrunc; sync`,{retry:false,timeout:60000});
  }
  const h=await this.readAt('/dev/block/sda',0,8*C.BS),t=await this.readAt('/dev/block/sda',info.gpt.diskBytes-8*C.BS,8*C.BS);
  assert(C.sha(h)===plan.newHeadSha256&&C.sha(t)===plan.newTailSha256,'GPT 写后读回失败，停止并保留 Recovery');C.parseGpt(h,t,info.gpt.diskBytes);
  this.save('gpt-verified');
  await this.adbCall(['reboot','bootloader'],{retry:false});await this.waitState('fastboot');
  assert(/product:\s*polaris\b/.test(this.fb(['getvar','product'])));
  assert(new RegExp('partition-size:darwin:\\s*0x0*'+plan.partitionBytes.toString(16)+'\\b','i').test(this.fb(['getvar','partition-size:darwin'])),'Bootloader 未识别新分区大小');
  console.log('完整 iOS 数据区已读回验证，不再创建安卓 userdata。');
  this.fb(['boot',this.local(this.manifest.recovery)],{timeout:60000});await this.waitState('recovery');
  await this.shell('if [ ! -c /dev/null ]; then rm /dev/null; mknod /dev/null c 1 3; chmod 666 /dev/null; fi');
  assert(await this.shell('readlink -f /dev/block/by-name/darwin')===this.state.darwinDevice);
  assert(Number(await this.shell('blockdev --getsize64 /dev/block/by-name/darwin'))===plan.partitionBytes);
  const inspected=await this.readGptOnly();assert(C.sha(inspected.head)===plan.newHeadSha256&&C.sha(inspected.tail)===plan.newTailSha256);
  this.state.gptVerified=true;this.save('ready-for-system');
 }
 async readGptOnly(){const n=this.state.diskBytes;return C.parseGpt(await this.readAt('/dev/block/sda',0,8*C.BS),await this.readAt('/dev/block/sda',n-8*C.BS,8*C.BS),n);}
 assertSavedGpt(gpt){
  let expected=this.state.finalGptSha256;
  if(!expected){
   const suffix=this.state.fresh?'planned':'before';
   const original=C.parseGpt(fs.readFileSync(path.join(this.session,'gpt-head.'+suffix)),fs.readFileSync(path.join(this.session,'gpt-tail.'+suffix)),this.state.diskBytes);
   expected=C.gptFingerprint(original);
  }
  assert(C.gptFingerprint(gpt)===expected,'GPT 元数据在安装期间变化');
 }
 async remoteHash(offset,bytes){
  assert(offset%C.BS===0&&bytes%C.BS===0&&offset+bytes<=this.state.partitionBytes);
  const h=(await this.shell(`dd if=/dev/block/by-name/darwin bs=4096 skip=${offset/C.BS} count=${bytes/C.BS} 2>/dev/null | sha256sum`,{timeout:300000})).split(/\s+/)[0];assert(/^[0-9a-f]{64}$/.test(h),'读回摘要无效');return h;
 }
 async writeExtent(purpose,offset,buffer){
  assertWriteRange(purpose,offset,buffer.length,this.state);await this.identity();
  const remote=await this.stage(buffer);this.writesStarted=true;
  await this.shell(`dd if=${remote} of=/dev/block/by-name/darwin bs=4096 seek=${offset/C.BS} count=${buffer.length/C.BS} conv=notrunc; sync`,{retry:false,timeout:120000});
  assert(await this.remoteHash(offset,buffer.length)===C.sha(buffer),'写入后读回不一致，保持 Recovery');
 }
 async installSystems(){
  const resume=this.resumeProgress;
  for(const e of this.manifest.images){
   let first=0;
   if(resume?.phase==='system-'+e.name&&Number.isSafeInteger(resume.imageProgress)&&resume.imageProgress>0&&resume.imageProgress<=e.bytes&&resume.imageProgress%C.BS===0){
    if(await this.remoteHash(e.offset,resume.imageProgress)===await hashPrefix(this.local(e),resume.imageProgress))first=resume.imageProgress;
   }
   this.save('system-'+e.name);await this.identity();
   const prior=resume&&this.manifest.images.findIndex(x=>'system-'+x.name===resume.phase)>this.manifest.images.indexOf(e);
   if(first===e.bytes||((!this.state.fresh||prior)&&await this.remoteHash(e.offset,e.bytes)===e.sha256)){console.log(e.name+' 已一致，跳过。');continue;}
   const fd=fs.openSync(this.local(e),'r');
   try{for(let at=first;at<e.bytes;){const bytes=Math.min(64*1024**2,e.bytes-at),b=Buffer.allocUnsafe(bytes);let got=0;while(got<bytes){const n=fs.readSync(fd,b,got,bytes-got,at+got);assert(n>0);got+=n;}
    await this.writeExtent('system',e.offset+at,b);at+=bytes;this.save('system-'+e.name,{imageProgress:at});console.log(e.name+' '+(100*at/e.bytes).toFixed(1)+'%（已读回）');}
   }finally{fs.closeSync(fd);}
   assert(await this.remoteHash(e.offset,e.bytes)===e.sha256,'系统镜像整体读回失败');
  }
  this.save('system-images-verified');
 }
 async initializeData(){
  assert(this.state.fresh&&this.state.wipeApproved&&this.state.gptVerified);
  await this.identity();const spec=this.manifest.formatter,b=fs.readFileSync(this.local(spec));assert(C.sha(b)===spec.sha256);
  const remote=await this.stage(b,'mkfs.hfsplus');await this.shell('chmod 700 '+remote,{retry:false});
  this.save('initializing-fresh-data');await this.identity();this.writesStarted=true;
  await this.shell(`${remote} -s -J -b 4096 -U 0 -G 0 -M 755 -v Data -O ${C.DATA_OFFSET} /dev/block/by-name/darwin`,{retry:false,timeout:300000});
  await this.shell('sync',{retry:false});
  const header=await this.readAt('/dev/block/by-name/darwin',C.DATA_OFFSET,C.BS);
  existingData(header,this.state.partitionBytes);
  assert(header.readUInt32BE(1072)>0&&header.readUInt32BE(1072)<header.readUInt32BE(1068),'Invalid free block count');
  const alt=await this.readAt('/dev/block/by-name/darwin',this.state.partitionBytes-C.BS,C.BS);
  assert(header.subarray(1024,1536).equals(alt.subarray(C.BS-1024,C.BS-512)),'HFSX alternate volume header mismatch');
  this.save('fresh-data-initialized',{formattedDataBytes:this.state.partitionBytes-C.DATA_OFFSET,initialFreeBytes:header.readUInt32BE(1072)*C.BS});
 }
 async installBoot(personalized){
  assert(this.state.phase==='system-images-verified'||this.state.phase==='fresh-data-initialized','系统或 Data 未完成验证');
  await this.identity();
  if(!this.state.fresh)assert(existingData(await this.readAt('/dev/block/by-name/darwin',C.DATA_OFFSET,C.BS),this.state.partitionBytes)===this.state.dataHeaderSha256,'更新期间 Data 卷头变化');
  const gpt=await this.readGptOnly();this.assertSavedGpt(gpt);
  const image=path.join(this.session,'boot-personalized.img');fs.writeFileSync(image,personalized.image);this.save('ready-to-flash-boot',{newBootSha256:personalized.sha256,newBootBytes:personalized.image.length});
  await this.adbCall(['reboot','bootloader'],{retry:false});await this.waitState('fastboot');
  assert(/product:\s*polaris\b/.test(this.fb(['getvar','product'])));
  assert(/Device unlocked:\s*true/i.test(this.fb(['oem','device-info'])));
  this.writesStarted=true;this.fb(['flash','boot',image],{timeout:120000});this.save('boot-flashed');
  this.fb(['boot',this.local(this.manifest.recovery)],{timeout:60000});await this.waitState('recovery');
  const back=await this.readAt('/dev/block/by-name/boot',0,Math.ceil(personalized.image.length/C.BS)*C.BS);
  assert(C.sha(back.subarray(0,personalized.image.length))===personalized.sha256,'boot 读回校验失败，请保持 Recovery');this.save('complete',{bootReadbackSha256:personalized.sha256});
  console.log('完成：系统、Data 几何和 boot 均已核验。正在启动日用版。');
  await this.adbCall(['reboot'],{retry:false});
 }
 async execute({checkOnly=false}={}){
  await this.verifyFiles();if(checkOnly==='files')return;
  await this.connect();const info=await this.inspect(),mac=await this.factoryMac(info.gpt),calibration=await this.calibrateRtc();
  const plan=info.plan;
  const fresh=!!(!info.darwin || info.userdata || info.darwin.first!==plan.darwinFirst || info.darwin.last!==plan.darwinLast);
  console.log('设备：MIX 2S / '+this.serial+'；UFS LUN0 '+(info.gpt.diskBytes/C.GIB).toFixed(2)+' GiB');
  console.log(fresh?'模式：全空间安装。清空安卓、其他系统及原 iOS 数据，重新建立一个 iOS 数据区。':'模式：全空间布局已存在。更新系统与 boot，保留现有 iOS Data。');
  console.log('iOS 分区 '+plan.partitionBytes+' 字节；Data '+(plan.partitionBytes-C.DATA_OFFSET)+' 字节（系统保留 '+C.DATA_OFFSET+' 字节）。');
  if(fresh)console.log('待清空分区：'+plan.erasedPartitions.map(e=>e.name+' ('+e.bytes+' 字节)').join(', '));
  console.log('本机无线地址已从 persist 只读取得，包内没有共享无线地址。');
  console.log('已读取目标手机 RTC 并按电脑时间生成本机校准；请确保电脑时间正确。');
  if(checkOnly){console.log('只读预检完成，没有写入分区或格式化。手机留在 Recovery。');return;}
  const rl=this.prompt?null:readline.createInterface({input:process.stdin,output:process.stdout});
  const question=q=>this.prompt?this.prompt(q):rl.question(q);
  try{
   if(fresh){
    const token='ERASE-ALL-'+this.serial;assert((await question('这会清空上述分区内的全部数据，包括原 iOS 数据。确认已备份后，输入 '+token+' 继续：')).trim()===token,'未确认清空，已停止');
   }else assert((await question('确认更新这台手机的系统与 boot，保留数据？输入 UPDATE：')).trim()==='UPDATE','未确认更新，已停止');
  }finally{if(rl)rl.close();}
  // Personalize before any destructive operation. A template is never flashed.
  const personalized=await this.personalizedBoot(mac,calibration);
  this.session=path.join(this.sessionRoot,this.serial+'-'+new Date().toISOString().replaceAll(/[:.]/g,'-'));fs.mkdirSync(this.session,{recursive:true});
  durableFile(path.join(this.session,'gpt-head.before'),info.gpt.head,true);durableFile(path.join(this.session,'gpt-tail.before'),info.gpt.tail,true);
  const prior=await this.readAt('/dev/block/by-name/boot',0,64*1024**2);durableFile(path.join(this.session,'boot-before.img'),prior,true);
  this.state={serial:this.serial,serialLoaderSha256:C.SERIAL_LOADER_SHA256,release:this.manifest.release,manifestSha256:C.sha(fs.readFileSync(path.join(this.root,'manifest.json'))),fresh,wipeApproved:fresh,
   diskBytes:info.gpt.diskBytes,partitionBytes:fresh?plan.partitionBytes:info.darwin.bytes,images:this.manifest.images,
   darwinDevice:'/dev/block/sda'+((fresh?plan.darwinIndex:info.darwin.index)+1),gptVerified:!fresh,
   erasedDevices:plan.erasedPartitions.flatMap(e=>['/dev/block/by-name/'+e.name,'/dev/block/sda'+(e.index+1)]),
   originalHeadSha256:C.sha(info.gpt.head),originalTailSha256:C.sha(info.gpt.tail),
   finalHeadSha256:fresh?plan.newHeadSha256:C.sha(info.gpt.head),finalTailSha256:fresh?plan.newTailSha256:C.sha(info.gpt.tail),
   finalGptSha256:C.gptFingerprint(fresh?C.parseGpt(plan.head,plan.tail,info.gpt.diskBytes):info.gpt),
   previousBootSha256:C.sha(prior),previousBootBytes:prior.length,newBootSha256:personalized.sha256,rtcCalibration:calibration,
   dataHeaderSha256:fresh?null:existingData(await this.readAt('/dev/block/by-name/darwin',C.DATA_OFFSET,C.BS),info.darwin.bytes)};
  if(fresh){durableFile(path.join(this.session,'gpt-head.planned'),plan.head,true);durableFile(path.join(this.session,'gpt-tail.planned'),plan.tail,true);}
  this.save('backup-complete');await this.unmountTargets(info);
  if(fresh)await this.applyGpt(info,plan);
  await this.installSystems();if(fresh)await this.initializeData();
  await this.installBoot(personalized);
 }
 async resume(session){
  await this.verifyFiles();
  this.session=path.resolve(session);const saved=JSON.parse(fs.readFileSync(path.join(this.session,'state.json')));
  assert(saved.release===this.manifest.release&&saved.manifestSha256===C.sha(fs.readFileSync(path.join(this.root,'manifest.json'))),'恢复记录与安装包不符');
  assert(saved.serialLoaderSha256===C.SERIAL_LOADER_SHA256,'恢复记录使用了其他版本的引导程序，请使用原安装器继续');
  assert(saved.phase!=='complete'&&saved.gptVerified&&(!saved.fresh||saved.wipeApproved),'恢复阶段不支持自动继续；请保留备份');
  assert(JSON.stringify(saved.images)===JSON.stringify(this.manifest.images),'恢复镜像列表不符');
  const backup=fs.readFileSync(path.join(this.session,'boot-before.img'));assert(backup.length===64*1024**2&&C.sha(backup)===saved.previousBootSha256);
  for(const [name,expected] of [['gpt-head.before',saved.originalHeadSha256],['gpt-tail.before',saved.originalTailSha256]])assert(C.sha(fs.readFileSync(path.join(this.session,name)))===expected,'原分区表备份不符');
  await this.connect(C.validSerial(saved.serial));
  this.state=saved;await this.identity();const gpt=await this.readGptOnly();
  this.assertSavedGpt(gpt);
  const darwin=gpt.entries.find(e=>e.name==='darwin');assert(darwin&&darwin.bytes===saved.partitionBytes&&saved.darwinDevice==='/dev/block/sda'+(darwin.index+1));
  const boot=await this.readAt('/dev/block/by-name/boot',0,64*1024**2);
  assert(C.sha(boot)===saved.previousBootSha256||(saved.newBootBytes&&C.sha(boot.subarray(0,saved.newBootBytes))===saved.newBootSha256),'boot 已变化，拒绝自动继续');
  const token='RESUME-'+this.serial,rl=this.prompt?null:readline.createInterface({input:process.stdin,output:process.stdout});
  try{const answer=this.prompt?await this.prompt('继续已授权的安装（'+saved.phase+'），输入 '+token+'：'):await rl.question('继续已授权的安装（'+saved.phase+'），输入 '+token+'：');assert(answer.trim()===token,'未确认继续');}finally{if(rl)rl.close();}
  const mac=await this.factoryMac(gpt),personalized=await this.personalizedBoot(mac,saved.rtcCalibration);
  assert(personalized.sha256===saved.newBootSha256,'恢复 boot 个性化结果不一致');
  const formatted=saved.formattedDataBytes;
  if(formatted)existingData(await this.readAt('/dev/block/by-name/darwin',C.DATA_OFFSET,C.BS),saved.partitionBytes);
  this.resumeProgress={phase:saved.phase,imageProgress:saved.imageProgress};this.writesStarted=true;await this.installSystems();
  if(saved.fresh&&!formatted)await this.initializeData();
  await this.installBoot(personalized);
 }
}
async function main(){
 const mode=process.argv[2]||'--check';assert(['--verify','--check','--install','--resume'].includes(mode),'Use --verify / --check / --install / --resume');
 const installer=new Installer(process.env.HAKIOS_PACKAGE_ROOT||__dirname);
 try{
  if(mode==='--resume'){
   const sessions=fs.existsSync(installer.sessionRoot)?fs.readdirSync(installer.sessionRoot).map(n=>path.join(installer.sessionRoot,n)).filter(p=>fs.existsSync(path.join(p,'state.json'))&&JSON.parse(fs.readFileSync(path.join(p,'state.json'))).phase!=='complete'):[];
   assert(process.argv[3]||sessions.length===1,'请指定要恢复的 sessions 子目录，或确保只有一个未完成记录');
   await installer.resume(process.argv[3]||sessions[0]);
  }else await installer.execute({checkOnly:mode==='--verify'?'files':mode==='--check'});
 }
 catch(e){console.error('\n停止：'+e.message);if(installer.session)console.error('本机分区表和原 boot 已保存在：'+installer.session);
  if(installer.writesStarted)console.error('写入已开始：请保持 Recovery/Fastboot，保留 sessions 目录；不要手动格式化或盲目重分区。');process.exitCode=1;
 }
}
module.exports={Installer,listedPhones,validateManifest,existingData,assertWriteRange,contained,hashFile};
if(require.main===module)main().catch(e=>{console.error(e.stack);process.exitCode=1;});
