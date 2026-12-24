'use strict';
const fs = require('node:fs');
const path = require('node:path');
const { createHash } = require('node:crypto');

const root = path.resolve(__dirname, '..');
const entries = fs.readFileSync(path.join(root, 'SHA256SUMS'), 'utf8').trimEnd().split(/\r?\n/);
const seen = new Set();
let errors = 0;

for (const line of entries) {
  const record = /^([0-9a-f]{64})  (.+)$/.exec(line);
  if (!record || record[2].split('/').some(p => !p || p === '.' || p === '..' || /[:\\]/.test(p))) {
    throw new Error('SHA256SUMS 中的文件路径或摘要格式不正确');
  }
  const [, expected, name] = record;
  if (seen.has(name)) throw new Error(`重复的校验项 ${name}`);
  seen.add(name);
  try {
    const file = path.join(root, name);
    if (!fs.realpathSync(file).startsWith(root + path.sep) || !fs.statSync(file).isFile()) {
      throw new Error('文件不在仓库内');
    }
    const actual = createHash('sha256').update(fs.readFileSync(file)).digest('hex');
    if (actual !== expected) throw new Error('SHA-256 不匹配');
  } catch (error) {
    console.error(`${name}  ${error.message}`);
    errors++;
  }
}
if (errors) {
  console.error(`${errors} 个文件未通过校验`);
  process.exitCode = 1;
} else {
  console.log(`校验通过，共 ${seen.size} 个文件。`);
}
