'use strict';
// Offline only. Set HAKIOS_PACKAGE_ROOT to also exercise the original set24d image.
const assert=require('node:assert/strict'),fs=require('node:fs'),path=require('node:path');
const os=require('node:os'),test=require('node:test');
const {Installer,listedPhones}=require('./full-installer-charging.cjs');
const C=require('./full-install-core-charging.cjs');
const loader=fs.readFileSync(path.join(__dirname,'../payloads/loader.efi'));
const serial='AbC_09-x';

function simulated(root=__dirname){
 const i=new Installer(root);
 i.serial=serial;
 i.devices=async()=>[{serial,state:'recovery',port:5037}];
 i.shell=async key=>{
  if(key==='getprop ro.product.device')return 'polaris';
  if(key==='getprop ro.serialno')return serial;
  assert.fail('Unexpected Recovery command: '+key);
 };
 i.command=i.fb=i.adbCall=i.waitState=()=>assert.fail('No device operations in this test');
 return i;
}

test('device-tree field holds 1–31 ASCII characters and a terminator',()=>{
 for(const value of ['Z',serial,'a'.repeat(31)])assert.equal(C.validSerial(value),value);
 for(const value of [null,undefined,123,'','0','00000000','Unknown','nuLL','XNULoader','-1','_2','X X',
  'A\0B','A\n','Ａ','a'.repeat(32)])assert.throws(()=>C.validSerial(value),/序列号/);
});

test('Recovery serial matches USB exactly, with fallback only for an empty property',async()=>{
 const i=simulated();
 assert.equal(await i.readDeviceSerial(),serial);
 const queries=[];
 i.shell=async key=>{queries.push(key);return key==='getprop ro.boot.serialno'?serial:'';};
 assert.equal(await i.readDeviceSerial(),serial);
 assert.deepEqual(queries,['getprop ro.serialno','getprop ro.boot.serialno']);
 for(const value of ['','unknown',serial.toLowerCase()]){
  i.shell=async key=>{if(value)assert.equal(key,'getprop ro.serialno');return value;};
  await assert.rejects(i.readDeviceSerial(),/序列号/);
 }
});

test('reject ambiguous, substituted or mismatched phones before reboot or write',async()=>{
 const i=simulated();
 await assert.rejects(i.connect('OtherPhone'),/原安装手机/);
 i.devices=async()=>[{state:'fastboot',serial},{state:'recovery',serial:'OtherPhone'}];
 await assert.rejects(i.connect(),/一台/);
 const j=simulated();
 j.shell=async key=>key==='getprop ro.product.device'?'polaris':'OtherPhone';
 await assert.rejects(j.connect(),/序列号/);
 j.state={serial};
 await assert.rejects(j.identity(),/序列号/);
 assert.equal(j.writesStarted,false);
});

test('only merge reports of the same transport from separate ADB servers',()=>{
 const row=serial+'\trecovery usb:1 transport_id:1\n',fb=serial+'\tfastboot\n';
 const replies=[{port:5037,text:row},{port:5039,text:row}];
 assert.deepEqual(listedPhones(replies),[{serial,state:'recovery',port:5037}]);
 assert.throws(()=>listedPhones([{port:5037,text:row+row}]),/多台/);
 assert.equal(listedPhones(replies,fb).length,2);
 assert.equal(listedPhones([],fb+fb).length,2);
 assert.equal(listedPhones([replies[0],{port:5039,text:'OtherPhone device\n'}]).length,2);
});

test('reject a mismatched Fastboot board serial before starting Recovery',async()=>{
 const i=simulated();
 i.devices=async()=>[{serial,state:'fastboot'}];
 i.fb=args=>{
  if(args.join(' ')==='getvar product')return 'product: polaris\n';
  assert.deepEqual(args,['getvar','serialno']);
  return 'serialno: OtherPhone\n';
 };
 await assert.rejects(i.connect(),/Fastboot 手机序列号/);
 assert.equal(i.writesStarted,false);
});

test('pin the serial-capable loader and reject legacy installation sessions',async()=>{
 C.verifySerialLoader(loader);
 const corrupt=Buffer.from(loader);corrupt[0]^=1;
 assert.throws(()=>C.verifySerialLoader(corrupt),/loader\.efi/);
 const i=simulated(),session=fs.mkdtempSync(path.join(os.tmpdir(),'polaris-serial-test-'));
 i.verifyFiles=async()=>{};
 try{
  const manifestSha256=C.sha(fs.readFileSync(path.join(__dirname,'manifest.json')));
  fs.writeFileSync(path.join(session,'state.json'),JSON.stringify({release:i.manifest.release,manifestSha256,serial}));
  await assert.rejects(i.resume(session),/原安装器/);
 }finally{
  fs.unlinkSync(path.join(session,'state.json'));fs.rmdirSync(session);
 }
});

test('personalize a real set24d template in memory, preserving the kernel and command line',
 {skip:!process.env.HAKIOS_PACKAGE_ROOT},async()=>{
 const i=simulated(process.env.HAKIOS_PACKAGE_ROOT),spec=i.manifest.boot;
 const original=fs.readFileSync(i.local(spec)),{selected,selectedStart}=C.bootTemplate(original,spec);
 assert.throws(()=>C.bootTemplate(original,{...spec,loader_sha256:C.SERIAL_LOADER_SHA256}),/Matching XNUP/);
 i.serialLoader=loader;
 i.targetSensors=[{path:'config/test',data:Buffer.from('test').toString('base64')}];
 const mac='02:12:34:56:78:9a',calibration={rtc:100000,utc:1800000000};
 const result=await i.personalizedBoot(mac,calibration),{blob}=C.decodeBoot(result.image);
 const rows=C.payloadRecords(blob,selectedStart);
 assert.deepEqual(rows.get('device.serial').data,Buffer.from(serial+'\0','ascii'));
 assert.deepEqual(rows.get('loader.efi').data,loader);
 for(const name of ['kernel','kernel.ver','cmdline','resident','usb.driver','usb.live'])
  assert(rows.get(name).data.equals(selected.get(name).data),name);
 assert.equal((rows.get('slpi.dma').offset-selectedStart)%16384,0);
 assert.equal(blob.toString('ascii',result.macOffsetInBlob,result.macOffsetInBlob+17),mac);
 assert.equal(blob.readBigUInt64LE(result.rtcOffsetInBlob+8),BigInt(calibration.rtc));
 assert.equal((await i.personalizedBoot(mac,calibration)).sha256,result.sha256);
});
