'use strict';
const net=require('node:net');
function query(port,command){return new Promise(resolve=>{
 const sock=net.connect({host:'127.0.0.1',port});let data=Buffer.alloc(0),done=false;
 const finish=value=>{if(done)return;done=true;sock.destroy();resolve(value);};
 sock.setTimeout(3000,()=>finish('timeout'));sock.on('error',e=>finish(e.code));
 sock.on('connect',()=>sock.write(command.length.toString(16).padStart(4,'0')+command));
 sock.on('data',b=>{data=Buffer.concat([data,b]);if(data.length<8)return;const len=parseInt(data.subarray(4,8).toString(),16);if(data.length>=8+len)finish(data.subarray(0,4).toString()+': '+data.subarray(8,8+len).toString());});
 });}
module.exports={query};
if(require.main===module)(async()=>{for(const port of [5037,5039,5047])console.log(JSON.stringify({port,version:await query(port,'host:version'),devices:await query(port,'host:devices-l')}));})();
