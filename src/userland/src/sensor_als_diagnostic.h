/* SPDX-License-Identifier: MIT -- log native ALS acceptance; no result overrides. */
typedef BOOL (*HSAddALS)(id,SEL,void *);
static HSAddALS native_add_als;
static BOOL diagnostic_add_als(id object,SEL selector,void *service){
 BOOL accepted=native_add_als(object,selector,service);
 hid_log("sensor-als: native module accepted service=%p result=%d\n",service,accepted);return accepted;
}
typedef id (*HSALSCopy)(id,SEL,id) __attribute__((ns_returns_retained));
static HSALSCopy native_copy_als;
static id __attribute__((ns_returns_retained)) diagnostic_copy_als(id object,SEL selector,id key){
 id value=native_copy_als(object,selector,key);
 if([key isEqual:@"BLControlAlsSupported"]){static unsigned logs;if(logs++<12)hid_log("sensor-als: native support=%s\n",[[value description] UTF8String]?:"nil");}
 return value;
}
static void als_diagnostic_install(void){
 Class cls=objc_getClass("CBABModuleiOS");SEL selector=sel_registerName("addHIDServiceClient:");
 Method m=class_getInstanceMethod(cls,selector);
 if(m&&!strcmp(method_getTypeEncoding(m),"B24@0:8^{__IOHIDServiceClient=}16")){
  native_add_als=(HSAddALS)method_getImplementation(m);class_replaceMethod(cls,selector,(IMP)diagnostic_add_als,method_getTypeEncoding(m));
 }
 cls=objc_getClass("BLControl");selector=sel_registerName("copyBLControlPropertyWithkey:");m=class_getInstanceMethod(cls,selector);
 if(m&&!strcmp(method_getTypeEncoding(m),"@24@0:8@16")){
  native_copy_als=(HSALSCopy)method_getImplementation(m);class_replaceMethod(cls,selector,(IMP)diagnostic_copy_als,method_getTypeEncoding(m));
 }
}
