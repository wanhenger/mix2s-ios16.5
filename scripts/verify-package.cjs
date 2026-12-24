'use strict';
const fs=require('node:fs'),path=require('node:path'),crypto=require('node:crypto'),assert=require('node:assert/strict');
(async()=>{const lines=fs.readFileSync(path.join(__dirname,'SHA256SUMS'),'utf8').trim().split(/\r?\n/);let count=0;
for(const line of lines){const match=line.match(/^([0-9a-f]{64})  (.+)$/);assert(match,'Invalid checksum record');const rel=match[2];
assert(!path.isAbsolute(rel)&&!rel.split(/[\\/]/).includes('..'));const h=crypto.createHash('sha256');for await(const b of fs.createReadStream(path.join(__dirname,rel)))h.update(b);assert(h.digest('hex')===match[1],'Checksum mismatch: '+rel);count++;}
console.log('PASS: '+count+' package files verified. No phone accessed.');})().catch(e=>{console.error(e.message);process.exitCode=1;});
