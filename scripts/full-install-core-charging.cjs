'use strict';
const assert=require('node:assert/strict'),crypto=require('node:crypto'),zlib=require('node:zlib');
const BS=4096,GIB=1024**3,DATA_OFFSET=15*GIB;
// Pin the replacement independently of the original set24d template manifest.
const SERIAL_LOADER_SHA256='00c1b576e7aba2498b38a6f06d853119f0752ced438cf296bca62eb0364082b5';
const APFS=Buffer.from('ef57347c0000aa11aa1100306543ecac','hex');
const ZERO_GUID=Buffer.alloc(16);
const table=new Uint32Array(256);
for(let n=0;n<256;n++){let c=n;for(let k=0;k<8;k++)c=(c&1)?0xedb88320^(c>>>1):c>>>1;table[n]=c>>>0;}
function crc32(b){let c=0xffffffff;for(const n of b)c=table[(c^n)&255]^(c>>>8);return (c^0xffffffff)>>>0;}
const sha=b=>crypto.createHash('sha256').update(b).digest('hex');
function num64(b,at){const n=b.readBigUInt64LE(at);assert(n<=BigInt(Number.MAX_SAFE_INTEGER),'Integer exceeds safe range');return Number(n);}
function header(blob,offset,base,disk){
 assert(blob.length===8*BS,'GPT backup must be eight logical blocks');
 const b=blob.subarray(offset,offset+BS);assert(b.subarray(0,8).toString()==='EFI PART','Missing GPT signature');
 const size=b.readUInt32LE(12);assert(size>=92&&size<=BS&&b.readUInt32LE(8)===0x10000,'Unsupported GPT header');
 const check=Buffer.from(b.subarray(0,size));check.writeUInt32LE(0,16);assert(crc32(check)===b.readUInt32LE(16),'GPT header CRC mismatch');
 const h={size,my:num64(b,24),other:num64(b,32),first:num64(b,40),last:num64(b,48),
  entriesLba:num64(b,72),count:b.readUInt32LE(80),entrySize:b.readUInt32LE(84),guid:Buffer.from(b.subarray(56,72))};
 assert(h.count>=1&&h.count<=128&&h.entrySize===128,'Unsupported GPT entry geometry');
 assert(h.first>=6&&h.first<=h.last&&h.last<disk-1,'Invalid usable range');
 const at=(h.entriesLba-base)*BS,bytes=h.count*h.entrySize;
 assert(at>=0&&at+bytes<=blob.length,'GPT table outside saved blocks');
 h.tableOffset=at;h.table=Buffer.from(blob.subarray(at,at+bytes));
 assert(crc32(h.table)===b.readUInt32LE(88),'GPT entries CRC mismatch');return h;
}
function parseGpt(head,tail,diskBytes){
 assert(Number.isSafeInteger(diskBytes)&&diskBytes%BS===0&&diskBytes>=32*GIB,'Invalid UFS capacity');
 assert(head.length===8*BS&&head.readUInt16LE(510)===0xaa55&&head[450]===0xee,'Missing protective MBR');
 const disk=diskBytes/BS,ph=header(head,BS,0,disk),bh=header(tail,7*BS,disk-8,disk);
 assert(ph.my===1&&ph.other===disk-1&&bh.my===disk-1&&bh.other===1,'GPT reciprocal addresses mismatch');
 assert(ph.first===bh.first&&ph.last===bh.last&&ph.count===bh.count&&ph.entrySize===bh.entrySize&&ph.guid.equals(bh.guid),'GPT copies disagree');
 assert(!ph.guid.equals(ZERO_GUID),'Missing GPT disk GUID');
 assert(ph.table.equals(bh.table),'GPT entry copies differ');
 const entries=[],names=new Set(),guids=new Set();
 for(let i=0;i<ph.count;i++){
  const raw=ph.table.subarray(i*128,(i+1)*128);if(raw.subarray(0,16).equals(ZERO_GUID))continue;
  const first=num64(raw,32),last=num64(raw,40),name=raw.subarray(56,128).toString('utf16le').split('\0')[0];
  const guid=raw.subarray(16,32).toString('hex');
  assert(first>=ph.first&&last<=ph.last&&last>=first,'Partition outside usable range');
  assert(name&&!names.has(name),'Duplicate or empty GPT partition name');
  assert(guid!=='0'.repeat(32)&&!guids.has(guid),'Invalid or duplicate partition GUID');
  names.add(name);guids.add(guid);entries.push({index:i,name,first,last,bytes:(last-first+1)*BS,type:Buffer.from(raw.subarray(0,16)),guid,raw:Buffer.from(raw)});
 }
 const sorted=[...entries].sort((a,b)=>a.first-b.first);
 for(let i=1;i<sorted.length;i++)assert(sorted[i-1].last<sorted[i].first,'Overlapping GPT partitions');
 return {diskBytes,disk,ph,bh,entries,head:Buffer.from(head),tail:Buffer.from(tail)};
}
function seal(block,entries){const b=Buffer.from(block);b.writeUInt32LE(crc32(entries),88);b.writeUInt32LE(0,16);b.writeUInt32LE(crc32(b.subarray(0,b.readUInt32LE(12))),16);return b;}
// Saved tail windows can also contain the live filesystem's alternate header.
// Only GPT metadata is immutable across normal filesystem writes.
function gptFingerprint(gpt){
 const h=crypto.createHash('sha256');
 for(const b of [gpt.head.subarray(0,BS),gpt.head.subarray(BS,2*BS),gpt.ph.table,gpt.tail.subarray(7*BS,8*BS),gpt.bh.table])h.update(b);
 return h.digest('hex');
}
function planFresh(gpt,gib,minAndroidGiB=8,randomGuid=crypto.randomBytes(16)){
 assert(Number.isInteger(gib)&&gib>=20&&gib<=192,'Unsupported iOS partition size');
 assert(!gpt.entries.some(e=>e.name==='darwin'),'darwin already exists; use update or resume');
 const ud=gpt.entries.find(e=>e.name==='userdata');assert(ud,'No userdata partition');
 assert(ud.last===gpt.ph.last&&gpt.entries.every(e=>e.last<=ud.last),'userdata is not the final partition');
 const slot=Math.max(...gpt.entries.map(e=>e.index))+1;assert(slot<gpt.ph.count,'No GPT slot after existing partitions');
 assert(gpt.ph.table.subarray(slot*128,(slot+1)*128).equals(Buffer.alloc(128)),'New GPT slot is not empty');
 const last=Math.floor((gpt.ph.last+1)/512)*512-1,first=last+1-gib*GIB/BS;
 assert(first>=ud.first+minAndroidGiB*GIB/BS,'Not enough remaining Android userdata');
 assert(randomGuid.length===16&&!randomGuid.equals(ZERO_GUID)&&!gpt.entries.some(e=>e.guid===randomGuid.toString('hex')),'Invalid new GUID');
 const entries=Buffer.from(gpt.ph.table),e=Buffer.alloc(128);
 entries.writeBigUInt64LE(BigInt(first-1),ud.index*128+40);
 APFS.copy(e);randomGuid.copy(e,16);e.writeBigUInt64LE(BigInt(first),32);e.writeBigUInt64LE(BigInt(last),40);e.write('darwin',56,'utf16le');e.copy(entries,slot*128);
 const head=Buffer.from(gpt.head),tail=Buffer.from(gpt.tail);
 entries.copy(head,gpt.ph.tableOffset);seal(gpt.head.subarray(BS,2*BS),entries).copy(head,BS);
 entries.copy(tail,gpt.bh.tableOffset);seal(gpt.tail.subarray(7*BS,8*BS),entries).copy(tail,7*BS);
 const checked=parseGpt(head,tail,gpt.diskBytes);
 const changed=[];for(let i=0;i<gpt.ph.count;i++)if(!entries.subarray(i*128,(i+1)*128).equals(gpt.ph.table.subarray(i*128,(i+1)*128)))changed.push(i);
 assert(changed.length===2&&changed.includes(ud.index)&&changed.includes(slot),'Unexpected GPT modifications');
 assert(head.subarray(0,BS).equals(gpt.head.subarray(0,BS)),'Protective MBR changed');
 const d=checked.entries.find(p=>p.name==='darwin');assert(d.bytes===gib*GIB&&d.first%512===0);
 return {head,tail,gib,darwinIndex:slot,darwinFirst:first,darwinLast:last,partitionBytes:d.bytes,
  userdataIndex:ud.index,userdataFirst:ud.first,userdataLast:first-1,androidBytes:(first-ud.first)*BS,
  originalHeadSha256:sha(gpt.head),originalTailSha256:sha(gpt.tail),newHeadSha256:sha(head),newTailSha256:sha(tail)};
}
function availableSizes(gpt,choices,min=8){return choices.filter(n=>{try{planFresh(gpt,n,min);return true;}catch{return false;}});}
// Consume the complete contiguous OS data area, preserving firmware entries.
function planAll(gpt,randomGuid=crypto.randomBytes(16)){
 const dataNames=new Set(['userdata','darwin','linux','ubuntu','rootfs','home','windows','win','postmarketos','pmos','android_data']);
 const anchors=gpt.entries.filter(e=>e.name==='userdata'||e.name==='darwin');assert(anchors.length,'No recognized OS data region');
 const start=Math.min(...anchors.map(e=>e.first)),victims=gpt.entries.filter(e=>e.last>=start);
 assert(victims.every(e=>e.first>=start&&dataNames.has(e.name)),'Unknown/protected partition in OS data region; no automatic erase');
 const first=Math.ceil(start/512)*512,last=gpt.ph.last,bytes=(last-first+1)*BS;
 assert(bytes>=20*GIB&&bytes-DATA_OFFSET<=0xffffffff*BS,'Insufficient or unsupported Data capacity');
 assert(randomGuid.length===16&&!randomGuid.equals(ZERO_GUID)&&!gpt.entries.some(e=>e.guid===randomGuid.toString('hex')),'Invalid new GUID');
 const slot=Math.min(...victims.map(e=>e.index)),entries=Buffer.from(gpt.ph.table),entry=Buffer.alloc(128);
 for(const e of victims)entries.fill(0,e.index*128,(e.index+1)*128);
 APFS.copy(entry);randomGuid.copy(entry,16);entry.writeBigUInt64LE(BigInt(first),32);entry.writeBigUInt64LE(BigInt(last),40);entry.write('darwin',56,'utf16le');entry.copy(entries,slot*128);
 const head=Buffer.from(gpt.head),tail=Buffer.from(gpt.tail);
 entries.copy(head,gpt.ph.tableOffset);seal(gpt.head.subarray(BS,2*BS),entries).copy(head,BS);
 entries.copy(tail,gpt.bh.tableOffset);seal(gpt.tail.subarray(7*BS,8*BS),entries).copy(tail,7*BS);
 const checked=parseGpt(head,tail,gpt.diskBytes),d=checked.entries.find(e=>e.name==='darwin');assert(d.first===first&&d.last===last&&d.bytes===bytes);
 assert(head.subarray(0,BS).equals(gpt.head.subarray(0,BS)));
 for(const e of gpt.entries.filter(e=>e.last<start))assert(checked.entries.find(n=>n.index===e.index)?.raw.equals(e.raw),'Firmware entry changed');
 return {head,tail,partitionBytes:bytes,darwinIndex:slot,darwinFirst:first,darwinLast:last,
  erasedPartitions:victims.map(e=>({name:e.name,index:e.index,first:e.first,last:e.last,bytes:e.bytes})),
  originalHeadSha256:sha(gpt.head),originalTailSha256:sha(gpt.tail),newHeadSha256:sha(head),newTailSha256:sha(tail)};
}
function validMac(text){const s=String(text).trim().toLowerCase();assert(/^(?:[0-9a-f]{2}:){5}[0-9a-f]{2}$/.test(s),'Invalid device MAC format');const b=Buffer.from(s.replaceAll(':',''),'hex');assert(!(b[0]&1)&&b.some(n=>n!==0),'MAC must be nonzero unicast');return s;}
function parseMacFile(b){
 if(b.length===6)return validMac(b.toString('hex').match(/../g).join(':'));
 const s=b.toString('utf8').replace(/\0+$/,'').trim();
 if(/^(?:[0-9a-f]{2}:){5}[0-9a-f]{2}$/i.test(s))return validMac(s);
 if(/^[0-9a-f]{12}$/i.test(s))return validMac(s.match(/../g).join(':'));
 const m=s.match(/(?:^|\n)[ \t]*(?:Intf0MacAddress|wifi0|wlan0|macaddr|mac_address)[ \t]*=[ \t]*([0-9a-f]{12})[ \t]*(?:\r?\n|$)/i);
 assert(m,'Factory MAC file format not recognized');return validMac(m[1].match(/../g).join(':'));
}
function payloadRecords(blob,start){
 assert(blob.subarray(start,start+4).toString()==='XNUP');const total=blob.readUInt32LE(start+4)+8;
 assert(total>=32&&total<=0x4000000-0x1000&&start+total<=blob.length,'Bad payload length');
 let at=start+8;const r=new Map();
 while(at+24<=start+total){
  const name=blob.subarray(at,at+16).toString('ascii').split('\0')[0],size=blob.readUInt32LE(at+16),flags=blob.readUInt32LE(at+20);at+=24;
  if(!name){assert(at===start+total&&!size&&!flags);return r;}
  assert(/^[\w.-]+$/.test(name)&&!r.has(name)&&!flags&&at+size<=start+total);
  r.set(name,{offset:at,size,data:blob.subarray(at,at+size)});at+=Math.ceil(size/16)*16;
 }
 throw Error('Missing payload terminator');
}
function bootId(kernel,ramdisk){const h=crypto.createHash('sha1');for(const b of [kernel,ramdisk,Buffer.alloc(0)]){h.update(b);const n=Buffer.alloc(4);n.writeUInt32LE(b.length);h.update(n);}return Buffer.concat([h.digest(),Buffer.alloc(12)]);}
function decodeBoot(boot){
 assert(boot.subarray(0,8).toString()==='ANDROID!'&&boot.readUInt32LE(40)===1,'Expected Android boot header v1');
 const page=boot.readUInt32LE(36),ksize=boot.readUInt32LE(8),rsize=boot.readUInt32LE(16);
 assert(page===2048&&boot.readUInt32LE(24)===0&&boot.readUInt32LE(1632)===0&&num64(boot,1636)===0&&boot.readUInt32LE(1644)===1648,'Unsupported boot sections');
 const kernel=boot.subarray(page,page+ksize),rAt=page+Math.ceil(ksize/page)*page,ramdisk=boot.subarray(rAt,rAt+rsize);
 assert(kernel.length===ksize&&ramdisk.length===rsize&&boot.length===rAt+Math.ceil(rsize/page)*page);
 assert(boot.subarray(576,608).equals(bootId(kernel,ramdisk)),'Android boot SHA1 mismatch');
 assert(kernel[0]===0x1f&&kernel[1]===0x8b&&kernel[2]===8&&kernel[3]===0,'Unsupported gzip header');
 const infl=zlib.inflateRawSync(kernel.subarray(10),{info:true,maxOutputLength:80*1024**2});
 const end=10+infl.engine.bytesWritten,blob=infl.buffer;
 assert(kernel.readUInt32LE(end)===crc32(blob)&&kernel.readUInt32LE(end+4)===(blob.length>>>0),'Gzip integrity mismatch');
 const dtb=kernel.subarray(end+8);assert(dtb.length>=40&&dtb.readUInt32BE(0)===0xd00dfeed,'Missing device tree');
 return {page,blob,dtb,ramdisk,header:Buffer.from(boot.subarray(0,page))};
}
function validSerial(value){
 assert(typeof value==='string'&&/^[A-Za-z0-9][A-Za-z0-9_-]{0,30}$/.test(value)&&
  !/^(?:0+|unknown|null|xnuloader)$/i.test(value),'无法取得有效的手机序列号');
 return value;
}
function verifySerialLoader(loader){
 assert(Buffer.isBuffer(loader)&&sha(loader)===SERIAL_LOADER_SHA256,'支持本机序列号的 loader.efi 校验失败');
}
function bootTemplate(template,spec){
 assert(sha(template)===spec.sha256,'Boot template SHA256 mismatch');
 const b=decodeBoot(template);let selected,selectedStart;
 for(let start=b.blob.indexOf('XNUP');start>=0;start=b.blob.indexOf('XNUP',start+4)){
  try{const r=payloadRecords(b.blob,start);if(r.has('kernel')&&r.has('ramdisk')&&r.has('loader.efi')&&sha(r.get('kernel').data)===spec.kernel_sha256&&sha(r.get('loader.efi').data)===spec.loader_sha256&&sha(r.get('ramdisk').data)===spec.ramdisk_sha256){assert(!selected,'Ambiguous payload');selected=r;selectedStart=start;}}catch(e){if(e.message==='Ambiguous payload')throw e;}
 }
 assert(selected,'Matching XNUP payload not found');
 assert(!selected.has('device.serial'),'Boot template already contains a device serial');
 return {b,selected,selectedStart};
}
function personalizeBoot(template,spec,mac,calibration,sensors,serial,loader){
 const deviceSerial=Buffer.from(validSerial(serial)+'\0','ascii');
 verifySerialLoader(loader);
 mac=validMac(mac);
 const {b,selected,selectedStart}=bootTemplate(template,spec);
 const ram=selected.get('ramdisk'),at=ram.offset+spec.mac_offset_in_ramdisk,marker=Buffer.from(spec.mac_marker);
 assert(marker.length===17&&spec.mac_offset_in_ramdisk%BS===0&&spec.mac_offset_in_ramdisk+BS<=ram.size);
 assert(b.blob.subarray(at,at+17).equals(marker)&&b.blob.subarray(at+17,at+BS).equals(Buffer.alloc(BS-17)),'MAC extent not a plain isolated file block');
 assert(spec.rtc_personalization_required===true&&calibration,'Target RTC calibration required');
 assert(Number.isSafeInteger(calibration.rtc)&&calibration.rtc>0&&calibration.rtc<=0xffffffff,'Invalid target RTC counter');
 assert(Number.isSafeInteger(calibration.utc)&&calibration.utc>=1704067200&&calibration.utc<4102444800,'Invalid host UTC');
 const rtc=selected.get('rtc.cal');assert(rtc&&rtc.size===24&&rtc.data.equals(Buffer.alloc(24)),'RTC template must be uncalibrated');
 let blob=Buffer.from(b.blob);blob.write(mac,at,'ascii');
 blob.writeBigUInt64LE(0x31435452n,rtc.offset);
 blob.writeBigUInt64LE(BigInt(calibration.rtc),rtc.offset+8);
 blob.writeBigUInt64LE(BigInt(calibration.utc),rtc.offset+16);
 const restored=Buffer.from(blob);b.blob.copy(restored,at,at,at+17);b.blob.copy(restored,rtc.offset,rtc.offset,rtc.offset+24);
 assert(restored.equals(b.blob),'Unexpected MAC/RTC edit');
 assert(spec.sensor_personalization_required===true,'Sensor profile required');
 const sensor=sensorArchive(selected.get('slpi.files').data,sensors);
 const replacements=new Map([['slpi.files',sensor],['loader.efi',loader]]);
 const rows=[...selected].filter(([name])=>!['slpi.align','slpi.pad','slpi.dma'].includes(name))
  .map(([name,r])=>[name,replacements.get(name)??blob.subarray(r.offset,r.offset+r.size)]);
 rows.push(['device.serial',deviceSerial]);
 const payload=encodePayload(rows);const oldEnd=selectedStart+8+b.blob.readUInt32LE(selectedStart+4);
 assert(b.blob.subarray(oldEnd).equals(Buffer.alloc(b.blob.length-oldEnd)),'Unexpected executable after payload');
 blob=Buffer.concat([blob.subarray(0,selectedStart),payload,Buffer.alloc((-(selectedStart+payload.length))&15)]);
 const after=payloadRecords(blob,selectedStart);
 for(const [name,data] of rows)assert(after.get(name).data.equals(data),'Unintended payload change: '+name);
 assert((after.get('slpi.dma').offset-selectedStart)%16384===0,'SLPI DMA alignment');
 const kernel=Buffer.concat([zlib.gzipSync(blob,{level:6}),b.dtb]);
 const header=Buffer.from(b.header);header.writeUInt32LE(kernel.length,8);bootId(kernel,b.ramdisk).copy(header,576);
 const pad=n=>Buffer.alloc((b.page-n%b.page)%b.page);
 const result=Buffer.concat([header,kernel,pad(kernel.length),b.ramdisk,pad(b.ramdisk.length)]);
 assert(result.length<64*1024**2,'Personalized boot exceeds boot partition');
 const check=decodeBoot(result);assert(check.blob.equals(blob)&&check.dtb.equals(b.dtb)&&check.ramdisk.equals(b.ramdisk));
 return {image:result,sha256:sha(result),macOffsetInBlob:after.get('ramdisk').offset+spec.mac_offset_in_ramdisk,rtcOffsetInBlob:after.get('rtc.cal').offset,calibration};
}
function sparseExtents(b,spec){
 assert(b.length===spec.bytes&&sha(b)===spec.sha256,'Data template checksum mismatch');
 assert(b.readUInt32LE(0)===0xed26ff3a&&b.readUInt16LE(4)===1&&b.readUInt16LE(8)===28&&b.readUInt16LE(10)===12&&b.readUInt32LE(12)===BS,'Unsupported sparse image');
 assert(b.readUInt32LE(16)*BS===spec.partition_bytes&&spec.data_offset===DATA_OFFSET,'Sparse image geometry mismatch');
 const chunks=b.readUInt32LE(20);assert(chunks>0&&chunks<100000);let at=28,block=0;const extents=[];
 for(let i=0;i<chunks;i++){
  assert(at+12<=b.length,'Truncated sparse header');const type=b.readUInt16LE(at),blocks=b.readUInt32LE(at+4),size=b.readUInt32LE(at+8);
  assert(blocks>0&&size>=12&&at+size<=b.length,'Invalid sparse chunk');
  const offset=block*BS,bytes=blocks*BS;assert(offset+bytes<=spec.partition_bytes,'Sparse chunk exceeds partition');
  if(type===0xcac3)assert(size===12,'Bad DONT_CARE size');
  else {
   assert(offset>=DATA_OFFSET,'Data template overlaps system slots');
   if(type===0xcac1){assert(size===12+bytes);extents.push({offset,bytes,kind:'raw',data:b.subarray(at+12,at+size)});}
   else if(type===0xcac2){assert(size===16);extents.push({offset,bytes,kind:'fill',pattern:b.subarray(at+12,at+16)});}
   else throw Error('Unsupported sparse chunk type');
  }
  block+=blocks;at+=size;
 }
 assert(at===b.length&&block*BS===spec.partition_bytes,'Sparse image length mismatch');
 const primary=extents.find(e=>e.kind==='raw'&&e.offset<=DATA_OFFSET+1024&&e.offset+e.bytes>=DATA_OFFSET+1536);
 assert(primary,'Missing HFSX primary volume header');const atHeader=DATA_OFFSET+1024-primary.offset;
 assert(primary.data.toString('ascii',atHeader,atHeader+2)==='HX','Expected empty HFSX Data');
 assert(primary.data.readUInt32BE(atHeader+40)===BS&&primary.data.readUInt32BE(atHeader+44)*BS===spec.data_bytes,'HFSX Data geometry mismatch');
 return extents;
}
module.exports={BS,GIB,DATA_OFFSET,APFS,crc32,sha,parseGpt,planFresh,availableSizes,validMac,parseMacFile,decodeBoot,personalizeBoot,sparseExtents};
module.exports.planAll=planAll;
module.exports.gptFingerprint=gptFingerprint;

function sensorEntries(b){
 assert(b.subarray(0,8).equals(Buffer.from('SLPIFS1\0'))&&b.readUInt32LE(8)===b.length&&b.length<1048576);
 let at=16;const entries=new Map(),count=b.readUInt32LE(12);assert(count<=512);
 for(let i=0;i<count;i++){assert(at+16<=b.length);const n=b.readUInt32LE(at),mode=b.readUInt32LE(at+4),size=b.readUInt32LE(at+8);assert(!b.readUInt32LE(at+12)&&n>1&&n<=256&&at+16+n<=b.length);at+=16;assert(b[at+n-1]===0);const name=b.subarray(at,at+n-1).toString();assert(name.startsWith('/')&&!name.split('/').includes('..')&&!entries.has(name));at=Math.ceil((at+n)/8)*8;assert(at+size<=b.length);entries.set(name,[mode,Buffer.from(b.subarray(at,at+size))]);at+=Math.ceil(size/8)*8;}
 assert(at===b.length);return entries;
}
function sensorArchive(template,files){
 const e=sensorEntries(template);assert(![...e.keys()].some(n=>n.startsWith('/persist')||n.startsWith('/vendor/etc/sensors/registry')),'Private calibration in template');
 assert(Array.isArray(files)&&files.length>0&&files.length<=350,'Target sensor registry missing');let total=0;const seen=new Set();
 function add(name,data){assert(Buffer.byteLength(name)<256);e.set(name,[0o100444,data]);let parent=name;while((parent=parent.substring(0,parent.lastIndexOf('/')))||parent===''){e.set(parent||'/',[0o40555,Buffer.alloc(0)]);if(!parent)break;}}
 for(const f of files){assert(typeof f.path==='string'&&/^[-a-zA-Z0-9_./]+$/.test(f.path)&&!f.path.startsWith('/')&&!f.path.split('/').some(n=>n==='..'||!n)&&!seen.has(f.path),'Invalid sensor path');seen.add(f.path);const data=Buffer.from(f.data,'base64');total+=data.length;assert(data.length<=262144&&total<=768*1024);add('/persist/sensors/registry/'+f.path,data);if(f.path.startsWith('config/'))add('/vendor/etc/sensors/registry/'+f.path,data);}
 assert(e.size<=512);const pieces=[];let bytes=0;
 for(const [name,[mode,data]] of [...e].sort(([a],[b])=>a<b?-1:a>b?1:0)){const n=Buffer.from(name+'\0'),h=Buffer.alloc(16);h.writeUInt32LE(n.length);h.writeUInt32LE(mode,4);h.writeUInt32LE(data.length,8);pieces.push(h,n,Buffer.alloc((-(bytes+16+n.length))&7),data,Buffer.alloc((-data.length)&7));bytes+=16+n.length+((-(bytes+16+n.length))&7)+data.length+((-data.length)&7);}
 const h=Buffer.alloc(16);h.write('SLPIFS1\0');h.writeUInt32LE(bytes+16,8);h.writeUInt32LE(e.size,12);const result=Buffer.concat([h,...pieces]);assert(result.length===bytes+16&&result.length<1048576);sensorEntries(result);return result;
}
function encodePayload(input){
 const rows=[...input];let offset=8+rows.reduce((sum,[n,d])=>sum+24+Math.ceil(d.length/16)*16,0);
 if(offset%16){rows.push(['slpi.align',Buffer.alloc(0)]);offset+=24;}
 rows.push(['slpi.pad',Buffer.alloc((-(offset+48))&16383)],['slpi.dma',Buffer.alloc(65536)]);
 const pieces=[];for(const [name,data] of rows){const h=Buffer.alloc(24);assert(name.length<16);h.write(name);h.writeUInt32LE(data.length,16);pieces.push(h,data,Buffer.alloc((-data.length)&15));}pieces.push(Buffer.alloc(24));const body=Buffer.concat(pieces),h=Buffer.alloc(8);h.write('XNUP');h.writeUInt32LE(body.length,4);const result=Buffer.concat([h,body]);assert(result.length<0x3f00000,'Payload exceeds loader limit');return result;
}
Object.assign(module.exports,{sensorEntries,sensorArchive,encodePayload,payloadRecords,validSerial,verifySerialLoader,bootTemplate,SERIAL_LOADER_SHA256});
