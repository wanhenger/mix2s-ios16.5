"""Run the actual vnode storage adapters against bounded host file fixtures."""
from pathlib import Path
import subprocess
import tempfile

source = Path(__file__).resolve().parents[3] / "xnu/files/iokit/Kernel"
header = (source / "MiniPasscodeState.h").read_text()
storage = (source / "MiniPasscodeStorage.h").read_text()
adapter = storage[storage.index("static bool pc_file_attributes("):storage.index("static IOReturn pc_result(")]
prefix = r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <map>
#include <string>
#include <vector>
#include <openssl/evp.h>
enum { VREG=1,FREAD=1,FWRITE=2,O_NOFOLLOW=4,O_CREAT=8,UIO_READ=1,UIO_WRITE=2,
 UIO_SYSSPACE=0,IO_SYNC=0,MNT_WAIT=0 };
using caddr_t=char *;
struct File {unsigned type=VREG,uid=0,mode=0600;bool link=false,denied=false;std::vector<uint8_t> data;};
using vnode_t=File *;
using vfs_context_t=int;
struct vnode_attr {unsigned va_uid,va_mode;size_t va_data_size;};
#define VATTR_INIT(p) memset(p,0,sizeof(*(p)))
#define VATTR_WANTED(p,f) ((void)(p))
#define VATTR_SET(p,f,v) ((p)->f=(v))
static std::map<std::string,File> files;
static bool short_read,short_write,fsync_failed,close_failed;
static int vfs_context_kernel(){return 0;}
static int vfs_context_ucred(int){return 0;}
static int vfs_context_proc(int){return 0;}
static int vnode_vtype(vnode_t f){return (int)f->type;}
static int vnode_getattr(vnode_t f,vnode_attr *a,int){
 a->va_uid=f->uid;a->va_mode=f->mode;a->va_data_size=f->data.size();return 0;
}
static int vnode_setattr(vnode_t f,vnode_attr *a,int){f->data.resize(a->va_data_size);return 0;}
static int vnode_open(const char *p,int flags,int,int,vnode_t *out,int){
 auto it=files.find(p);if(it==files.end()){if(!(flags&O_CREAT))return ENOENT;it=files.emplace(p,File{}).first;}
 if(it->second.denied||((flags&O_NOFOLLOW)&&it->second.link))return EACCES;
 *out=&it->second;return 0;
}
static int vnode_close(vnode_t,int,int){return close_failed?EACCES:0;}
static int VNOP_FSYNC(vnode_t,int,int){return fsync_failed?EACCES:0;}
static int vn_rdwr(int direction,vnode_t f,caddr_t p,int size,int,int,int,int,int *residual,int){
 size_t n=(size_t)size;if(n>f->data.size())n=f->data.size();
 if((direction==UIO_READ&&short_read)||(direction==UIO_WRITE&&short_write))n/=2;
 if(direction==UIO_READ)memcpy(p,f->data.data(),n);else memcpy(f->data.data(),p,n);
 *residual=size-(int)n;return 0;
}
'''
crypto = r'''
static const char *const kPCFiles[2]={"password.0","password.1"};
static uint64_t pc_seconds(){return 100;}
static void pc_random(uint8_t *out,size_t n){memset(out,3,n);}
static void pc_digest(const void *p,size_t n,uint8_t *out){
 unsigned size=0;assert(EVP_Digest(p,n,out,&size,EVP_sha256(),NULL)==1&&size==32);
}
static void pc_derive(const uint8_t *,size_t,const uint8_t *,uint8_t *){assert(false);}
'''
test = r'''
int main(){
 PCRecord password={};password.magic=0x31434f4c534b4148ULL;
 password.version=1;password.enabled=1;password.iterations=PC_ITERATIONS;password.generation=1;
 memset(password.salt,4,sizeof(password.salt));memset(password.verifier,5,sizeof(password.verifier));pc_sign(&password);
 assert(pc_write(0,&password)==0&&files["password.0"].data.size()==112);
 PCRecord back={};assert(pc_read(0,&back)==0&&!memcmp(&back,&password,112));
 auto preserved=files["password.0"].data;
 pc_input_write(&password,PC_INPUT_FOUR);
 assert(pc_input_read(&password)==PC_INPUT_FOUR&&files[kPCInputFile].data.size()==80);
 assert(files["password.0"].data==preserved);
 PCRecord changed=password;changed.salt[0]^=1;assert(pc_input_read(&changed)==PC_INPUT_UNKNOWN);
 auto input=files[kPCInputFile].data;
 for(size_t i=0;i<input.size();i++){
  files[kPCInputFile].data=input;files[kPCInputFile].data[i]^=1;
  assert(pc_input_read(&password)==PC_INPUT_UNKNOWN);
 }
 for(size_t n=0;n<80;n++){
  files[kPCInputFile].data=input;files[kPCInputFile].data.resize(n);
  assert(pc_input_read(&password)==PC_INPUT_UNKNOWN);
 }
 files[kPCInputFile].data=input;files[kPCInputFile].data.push_back(0);
 assert(pc_input_read(&password)==PC_INPUT_UNKNOWN);
 files[kPCInputFile].data=input;
 for(unsigned mode:{0u,0644u,0666u,0777u}){
  files[kPCInputFile].mode=mode;assert(pc_input_read(&password)==PC_INPUT_UNKNOWN);
  pc_input_write(&password,PC_INPUT_SIX);assert(files[kPCInputFile].data==input);
 }
 files[kPCInputFile].mode=0600;files[kPCInputFile].uid=501;
 assert(pc_input_read(&password)==PC_INPUT_UNKNOWN);
 pc_input_write(&password,PC_INPUT_SIX);assert(files[kPCInputFile].data==input);
 files[kPCInputFile].uid=0;files[kPCInputFile].link=true;
 assert(pc_input_read(&password)==PC_INPUT_UNKNOWN);
 pc_input_write(&password,PC_INPUT_SIX);assert(files[kPCInputFile].data==input);
 files[kPCInputFile].link=false;short_write=true;
 pc_input_write(&password,PC_INPUT_SIX);
 assert(pc_input_read(&password)==PC_INPUT_UNKNOWN);short_write=false;
 pc_input_write(&password,PC_INPUT_SIX);
 assert(pc_input_read(&password)==PC_INPUT_SIX);
 short_read=true;assert(pc_input_read(&password)==PC_INPUT_UNKNOWN);short_read=false;
 close_failed=true;assert(pc_input_read(&password)==PC_INPUT_UNKNOWN);close_failed=false;
 assert(files["password.0"].data==preserved&&pc_read(0,&back)==0&&pc_valid(&back));
 fsync_failed=true;assert(pc_write(1,&password)==-1);fsync_failed=false;
 puts("PASS actual vnode adapters: legacy bytes preserved, optional metadata, binding, every corrupt/truncated byte, oversized files, root permissions, symlink refusal, short I/O, close/fsync failure");
}
'''
with tempfile.TemporaryDirectory() as temp:
    cpp = Path(temp) / "storage.cpp"
    binary = Path(temp) / "storage-test"
    cpp.write_text(prefix + header + crypto + adapter + test)
    subprocess.run(["clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-function", "-fsanitize=address,undefined", str(cpp),
                    "-lcrypto", "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
