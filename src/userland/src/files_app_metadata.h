/* Project app portals into the metadata expected by the native app-library UI. */
@interface NSObject (HakiosAppItemMetadata)
-(void)setFp_appContainerBundleIdentifier:(NSString *)identifier;
-(void)setFileURL:(NSURL *)url;
-(void)setDisplayName:(NSString *)name;
-(void)setContainerDisplayName:(NSString *)name;
-(void)setIsContainer:(BOOL)container;
@end
static id(*nativeVendorItem)(id,SEL,id,id,id,id,uint64_t,BOOL);
static id appVendorItem(id self,SEL selector,id vendor,id provider,id domain,id spotlight,uint64_t capabilities,BOOL fpfs){
 id item=nativeVendorItem(self,selector,vendor,provider,domain,spotlight,capabilities,fpfs);
 if(item&&[vendor isKindOfClass:HakiosStorageItem.class]){
  NSString *bundle=[vendor applicationBundleIdentifier];
  if(bundle.length){[item setFp_appContainerBundleIdentifier:bundle];[item setFileURL:[vendor fileURL]];[item setDisplayName:[vendor filename]];[item setContainerDisplayName:[vendor filename]];[item setIsContainer:YES];}
 }
 return item;
}
static void installApplicationMetadata(void){
 Method method=class_getInstanceMethod(NSClassFromString(@"FPItem"),sel_registerName("initWithVendorItem:provider:domain:spotlightDomainIdentifier:extensionCapabilities:useFPFS:"));
 if(method)nativeVendorItem=(void *)method_setImplementation(method,(IMP)appVendorItem);
}
