/* File identifiers scoped to the existing local provider storage directory.
 * HFSX does not supply the APFS document identifiers used by Apple's extension.
 * Never follow symlinks or escape the provider's document storage. */
#include <sys/stat.h>
#include <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
@interface NSObject (HakiosLocalStorage)
-(NSURL *)documentStorageURL;
@end
static NSURL *storageRoot(id provider){return [[provider documentStorageURL] URLByResolvingSymlinksInPath];}
#include "files_downloads.h"
#include "files_app_documents.h"
#include "files_trash_store.h"
#include "files_item_metadata.h"
static NSMutableDictionary *storagePaths;
static NSString *storageID(NSURL *root,NSURL *url){
 NSString *base=root.URLByResolvingSymlinksInPath.path,*path=url.URLByResolvingSymlinksInPath.path;
 if([base isEqual:path])return NSFileProviderRootContainerItemIdentifier;
 if([storageTrashRoot(root).URLByResolvingSymlinksInPath.path isEqual:path])return NSFileProviderTrashContainerItemIdentifier;
 if(![path hasPrefix:[base stringByAppendingString:@"/"]]&&!storageIsPublicDocument(url)&&!storageTrashRecord(root,url))return nil;
 struct stat st;if(lstat(url.fileSystemRepresentation,&st)||(!S_ISREG(st.st_mode)&&!S_ISDIR(st.st_mode)))return nil;
 NSString *identifier=[NSString stringWithFormat:@"hfsxid:%llx:%x",(unsigned long long)st.st_ino,st.st_gen];
 @synchronized(NSFileManager.class){if(!storagePaths)storagePaths=[NSMutableDictionary new];storagePaths[[base stringByAppendingFormat:@"|%@",identifier]]=path;}
 return identifier;
}
static NSURL *storageURL(id provider,NSString *identifier){
 NSURL *root=storageRoot(provider);
 if([identifier isEqual:NSFileProviderTrashContainerItemIdentifier])return storageEnsureTrash(root,NULL)?storageTrashRoot(root):nil;
 if([identifier isEqual:NSFileProviderRootContainerItemIdentifier]||[identifier isEqual:NSFileProviderWorkingSetContainerItemIdentifier])return root;
 if([identifier hasPrefix:@"hfsxid:"]){
  NSString *key=[root.path stringByAppendingFormat:@"|%@",identifier];NSString *cached;
  @synchronized(NSFileManager.class){cached=[[storagePaths[key] retain] autorelease];}
  NSURL *url=cached?[NSURL fileURLWithPath:cached]:nil;
  if(url&&[storageID(root,url) isEqual:identifier])return url;
  NSMutableArray *roots=[NSMutableArray arrayWithObject:root];for(NSDictionary *application in storageAppDocuments().allValues)[roots addObject:application[@"url"]];
  [roots addObjectsFromArray:storageTrashURLs(root,NULL)?:@[]];
  for(NSURL *searchRoot in roots){if([storageID(root,searchRoot) isEqual:identifier])return searchRoot;if(storageTrashRecord(root,searchRoot))continue;NSDirectoryEnumerator *enumerator=[NSFileManager.defaultManager enumeratorAtURL:searchRoot includingPropertiesForKeys:nil options:0 errorHandler:nil];for(NSURL *candidate in enumerator)if([storageID(root,candidate) isEqual:identifier])return candidate;}
  return nil;
 }
 /* Accept identifiers issued by the earlier test version while clients refresh. */
 if(![identifier hasPrefix:@"hfsx:"])return nil;
 NSData *data=[[[NSData alloc] initWithBase64EncodedString:[identifier substringFromIndex:5] options:0] autorelease];
 if(!data)return nil;
 NSString *relative=[[[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] autorelease];
 if(!relative.length||relative.isAbsolutePath)return nil;
 for(NSString *component in relative.pathComponents)if([component isEqual:@".."]||[component isEqual:@"."])return nil;
 NSURL *url=[root URLByAppendingPathComponent:relative];
 if(![url.URLByResolvingSymlinksInPath.path hasPrefix:[root.path stringByAppendingString:@"/"]])return nil;
 return url;
}
static NSError *storageError(NSInteger code){return [NSError errorWithDomain:NSFileProviderErrorDomain code:code userInfo:nil];}
@interface HakiosStorageItem:NSObject<NSFileProviderItem>{NSURL *_root,*_file;NSDictionary *_attrs;NSString *_identifier,*_parentIdentifier;NSDictionary *_application,*_trashRecord,*_metadata;}
-(instancetype)initWithRoot:(NSURL *)root file:(NSURL *)file;
@end
@implementation HakiosStorageItem
-(instancetype)initWithRoot:(NSURL *)root file:(NSURL *)file{self=[super init];if(self){_root=[root retain];_file=[file retain];_attrs=[[NSFileManager.defaultManager attributesOfItemAtPath:file.path error:NULL] retain];_application=[storageApplicationRoot(file) retain];_trashRecord=[storageTrashRecord(root,file) retain];_identifier=[storageID(root,file) copy];_metadata=[storageItemMetadata(root,_identifier,_attrs[NSFileCreationDate]) retain];_parentIdentifier=[(([_identifier isEqual:NSFileProviderRootContainerItemIdentifier]||[_identifier isEqual:NSFileProviderTrashContainerItemIdentifier]||_application)?NSFileProviderRootContainerItemIdentifier:(_trashRecord?NSFileProviderTrashContainerItemIdentifier:storageID(root,file.URLByDeletingLastPathComponent))) copy];}return self;}
-(void)dealloc{[_root release];[_file release];[_attrs release];[_identifier release];[_parentIdentifier release];[_application release];[_trashRecord release];[_metadata release];[super dealloc];}
-(NSString *)itemIdentifier{return _identifier;}
-(NSString *)parentItemIdentifier{return _parentIdentifier;}
-(NSString *)applicationBundleIdentifier{return _application[@"bundle"];}
-(NSDate *)lastUsedDate{return _metadata[@"lastUsed"];}
-(NSData *)tagData{return _metadata[@"tags"];}
-(NSNumber *)favoriteRank{return _metadata[@"favorite"];}
-(BOOL)isTrashed{return _trashRecord!=nil;}
-(NSDate *)trashedDate{return _trashRecord[@"deleted"];}
-(NSString *)filename{if([_identifier isEqual:NSFileProviderTrashContainerItemIdentifier])return @"最近删除";if(_application)return _application[@"name"];return [_identifier isEqual:NSFileProviderRootContainerItemIdentifier]?@"我的 iPhone":_file.lastPathComponent;}
-(NSString *)typeIdentifier{if([_attrs[NSFileType] isEqual:NSFileTypeDirectory])return @"public.folder";return [UTType typeWithFilenameExtension:_file.pathExtension].identifier?:@"public.data";}
-(NSFileProviderItemCapabilities)capabilities{if([_identifier isEqual:NSFileProviderTrashContainerItemIdentifier])return NSFileProviderItemCapabilitiesAllowsReading|NSFileProviderItemCapabilitiesAllowsContentEnumerating;if(_trashRecord)return NSFileProviderItemCapabilitiesAllowsReading|NSFileProviderItemCapabilitiesAllowsDeleting;BOOL root=[_identifier isEqual:NSFileProviderRootContainerItemIdentifier]||_application!=nil;NSFileProviderItemCapabilities c=NSFileProviderItemCapabilitiesAllowsReading|NSFileProviderItemCapabilitiesAllowsWriting;if([_attrs[NSFileType] isEqual:NSFileTypeDirectory])c|=NSFileProviderItemCapabilitiesAllowsContentEnumerating|NSFileProviderItemCapabilitiesAllowsAddingSubItems;if(!root)c|=NSFileProviderItemCapabilitiesAllowsRenaming|NSFileProviderItemCapabilitiesAllowsReparenting|NSFileProviderItemCapabilitiesAllowsDeleting|NSFileProviderItemCapabilitiesAllowsTrashing;return c;}
-(NSNumber *)documentSize{return _attrs[NSFileSize];}
-(NSNumber *)childItemCount{
 if(![_attrs[NSFileType] isEqual:NSFileTypeDirectory])return nil;
 BOOL trash=[_identifier isEqual:NSFileProviderTrashContainerItemIdentifier];
 NSArray *children=trash?storageTrashURLs(_root,NULL):[NSFileManager.defaultManager contentsOfDirectoryAtURL:_file includingPropertiesForKeys:nil options:NSDirectoryEnumerationSkipsHiddenFiles error:NULL];
 if(!children)return nil;
 NSUInteger count=0;for(NSURL *url in children){struct stat attributes;if(lstat(url.fileSystemRepresentation,&attributes)==0&&(S_ISREG(attributes.st_mode)||S_ISDIR(attributes.st_mode)))count++;}
 if([_identifier isEqual:NSFileProviderRootContainerItemIdentifier])count+=storageAppDocuments().count;
 return @(count);
}
-(NSDate *)creationDate{return _attrs[NSFileCreationDate];}
-(NSDate *)contentModificationDate{return _attrs[NSFileModificationDate];}
-(BOOL)isDownloaded{return YES;}
-(BOOL)isUploaded{return YES;}
-(NSURL *)fileURL{return _file;}
@end
static id storageItem(id provider,NSURL *url,NSError **error){struct stat st;if(!url||lstat(url.fileSystemRepresentation,&st)||(!S_ISDIR(st.st_mode)&&!S_ISREG(st.st_mode))){if(error)*error=storageError(NSFileProviderErrorNoSuchItem);return nil;}if(error)*error=nil;return [[[HakiosStorageItem alloc] initWithRoot:storageRoot(provider) file:url] autorelease];}
static NSError *storageOperationError(id provider,NSURL *target,NSError *error){
 if([error.domain isEqual:NSCocoaErrorDomain]&&error.code==NSFileWriteFileExistsError){id existing=storageItem(provider,target,NULL);if(existing)return [NSError fileProviderErrorForCollisionWithItem:existing];}
 return error;
}
static NSArray *storageSnapshot(id provider,NSURL *directory,BOOL workingSet,NSError **error){
 materializeSafariDownloads(provider);
 NSURL *root=storageRoot(provider);storagePurgeExpiredTrash(root);BOOL trash=[directory.URLByResolvingSymlinksInPath.path isEqual:storageTrashRoot(root).URLByResolvingSymlinksInPath.path];
 NSArray *urls=trash?storageTrashURLs(root,error):[NSFileManager.defaultManager contentsOfDirectoryAtURL:directory includingPropertiesForKeys:nil options:NSDirectoryEnumerationSkipsHiddenFiles error:error];
 if(!urls)return nil;
 NSMutableArray *items=[NSMutableArray array];
 if(workingSet){NSMutableArray *roots=[NSMutableArray arrayWithObject:root];for(NSDictionary *application in storageAppDocuments().allValues){[roots addObject:application[@"url"]];id item=storageItem(provider,application[@"url"],NULL);if(item)[items addObject:item];}
  for(NSURL *scanRoot in roots){NSDirectoryEnumerator *enumerator=[NSFileManager.defaultManager enumeratorAtURL:scanRoot includingPropertiesForKeys:nil options:NSDirectoryEnumerationSkipsHiddenFiles|NSDirectoryEnumerationSkipsPackageDescendants errorHandler:nil];for(NSURL *url in enumerator){id item=storageItem(provider,url,NULL);if([item itemIdentifier])[items addObject:item];}}
  for(NSURL *url in storageTrashURLs(root,NULL)){id item=storageItem(provider,url,NULL);if(item)[items addObject:item];}return items;}
 for(NSURL *url in urls){id item=storageItem(provider,url,NULL);if([item itemIdentifier])[items addObject:item];}
 if([directory.URLByResolvingSymlinksInPath.path isEqual:storageRoot(provider).path])for(NSDictionary *application in storageAppDocuments().allValues){id item=storageItem(provider,application[@"url"],NULL);if([item itemIdentifier])[items addObject:item];}
 return items;
}
static NSCache *storageAnchors;
static NSData *storageAnchor(NSArray *items){
 NSMutableArray *identifiers=[NSMutableArray array];for(id item in items)[identifiers addObject:[item itemIdentifier]];
 NSString *key=[@"hfsx2:" stringByAppendingString:NSUUID.UUID.UUIDString];
 @synchronized(NSFileManager.class){if(!storageAnchors){storageAnchors=[NSCache new];storageAnchors.countLimit=128;storageAnchors.totalCostLimit=4*1024*1024;}[storageAnchors setObject:identifiers forKey:key cost:identifiers.count*64];}
 return [key dataUsingEncoding:NSUTF8StringEncoding];
}
@interface HakiosStorageEnumerator:NSObject<NSFileProviderEnumerator>{id _provider;NSURL *_directory;BOOL _workingSet;}
-(instancetype)initWithProvider:(id)provider directory:(NSURL *)directory workingSet:(BOOL)workingSet;
@end
@implementation HakiosStorageEnumerator
-(instancetype)initWithProvider:(id)provider directory:(NSURL *)directory workingSet:(BOOL)workingSet{self=[super init];if(self){_provider=[provider retain];_directory=[directory retain];_workingSet=workingSet;}return self;}
-(void)dealloc{[_provider release];[_directory release];[super dealloc];}
-(void)invalidate{}
-(void)enumerateItemsForObserver:(id<NSFileProviderEnumerationObserver>)observer startingAtPage:(NSData *)page{
 (void)page;NSError *error=nil;NSArray *items=storageSnapshot(_provider,_directory,_workingSet,&error);
 if(!items){[observer finishEnumeratingWithError:error];return;}
 [observer didEnumerateItems:items];[observer finishEnumeratingUpToPage:nil];
}
-(void)currentSyncAnchorWithCompletionHandler:(void (^)(NSData *))completion{
 completion(storageAnchor(storageSnapshot(_provider,_directory,_workingSet,NULL)?:@[]));
}
-(void)enumerateChangesForObserver:(id<NSFileProviderChangeObserver>)observer fromSyncAnchor:(NSData *)anchor{
 NSString *key=anchor?[[[NSString alloc] initWithData:anchor encoding:NSUTF8StringEncoding] autorelease]:nil;
 NSArray *prior=key?[storageAnchors objectForKey:key]:nil;
 if(!prior){[observer finishEnumeratingWithError:storageError(NSFileProviderErrorSyncAnchorExpired)];return;}
 NSError *error=nil;NSArray *items=storageSnapshot(_provider,_directory,_workingSet,&error);
 if(!items){[observer finishEnumeratingWithError:error];return;}
 NSMutableSet *deleted=[NSMutableSet setWithArray:prior];for(id item in items)[deleted removeObject:[item itemIdentifier]];
 if(deleted.count)[observer didDeleteItemsWithIdentifiers:deleted.allObjects];
 [observer didUpdateItems:items];[observer finishEnumeratingChangesUpToSyncAnchor:storageAnchor(items) moreComing:NO];
}
@end
static void storageSignal(NSString *identifier){
 [[NSFileProviderManager defaultManager] signalEnumeratorForContainerItemIdentifier:identifier completionHandler:^(NSError *error){(void)error;}];
 [[NSFileProviderManager defaultManager] signalEnumeratorForContainerItemIdentifier:NSFileProviderWorkingSetContainerItemIdentifier completionHandler:^(NSError *error){(void)error;}];
}
static id physicalItem(id self,SEL cmd,id identifier,NSError **error){(void)cmd;id item=storageItem(self,storageURL(self,identifier),error);return item;}
static id physicalURL(id self,SEL cmd,id identifier){(void)cmd;return storageURL(self,identifier);}
static id physicalID(id self,SEL cmd,NSURL *url){(void)cmd;return storageID(storageRoot(self),url);}
static id physicalEnumerator(id self,SEL cmd,id identifier,NSError **error){(void)cmd;NSURL *url=storageURL(self,identifier);BOOL directory=NO;if(!url||![NSFileManager.defaultManager fileExistsAtPath:url.path isDirectory:&directory]||!directory){if(error)*error=storageError(NSFileProviderErrorNoSuchItem);return nil;}if(error)*error=nil;return [[[HakiosStorageEnumerator alloc] initWithProvider:self directory:url workingSet:[identifier isEqual:NSFileProviderWorkingSetContainerItemIdentifier]] autorelease];}
static BOOL validStorageName(NSString *name){return name.length&&![name isEqual:@"."]&&![name isEqual:@".."]&&[name rangeOfString:@"/"].location==NSNotFound&&[name rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].location==NSNotFound;}
static void physicalCreate(id self,SEL cmd,NSString *name,id parent,void(^completion)(id,NSError *)){(void)cmd;NSURL *directory=storageURL(self,parent);NSError *error=nil;if(!directory||storageIsTrashURL(storageRoot(self),directory)||[parent isEqual:NSFileProviderTrashContainerItemIdentifier]||!validStorageName(name)){completion(nil,storageError(NSFileProviderErrorNoSuchItem));return;}NSURL *url=[directory URLByAppendingPathComponent:name];BOOL ok=[NSFileManager.defaultManager createDirectoryAtURL:url withIntermediateDirectories:NO attributes:nil error:&error];if(!ok)error=storageOperationError(self,url,error);id item=ok?storageItem(self,url,&error):nil;completion(item,error);if(item)storageSignal([item parentItemIdentifier]);}
static void physicalMove(id self,id identifier,id parent,NSString *name,void(^completion)(id,NSError *)){NSURL *from=storageURL(self,identifier);NSString *oldParent=storageID(storageRoot(self),from.URLByDeletingLastPathComponent);NSURL *directory=storageURL(self,parent);NSError *error=nil;if([identifier isEqual:NSFileProviderRootContainerItemIdentifier]||[identifier isEqual:NSFileProviderTrashContainerItemIdentifier]||!from||storageIsTrashURL(storageRoot(self),from)||storageApplicationRoot(from)||!directory||[parent isEqual:NSFileProviderTrashContainerItemIdentifier]||storageIsTrashURL(storageRoot(self),directory)||!validStorageName(name)){completion(nil,storageError(NSFileProviderErrorNoSuchItem));return;}NSURL *to=[directory URLByAppendingPathComponent:name];BOOL ok=[NSFileManager.defaultManager moveItemAtURL:from toURL:to error:&error];if(!ok)error=storageOperationError(self,to,error);id item=ok?storageItem(self,to,&error):nil;if(item&&oldParent)storageSignal(oldParent);completion(item,error);if(item)storageSignal([item parentItemIdentifier]);}
static void physicalRename(id self,SEL cmd,id identifier,NSString *name,void(^completion)(id,NSError *)){(void)cmd;NSURL *url=storageURL(self,identifier);physicalMove(self,identifier,storageID(storageRoot(self),url.URLByDeletingLastPathComponent),name,completion);}
static void physicalReparent(id self,SEL cmd,id identifier,id parent,NSString *name,void(^completion)(id,NSError *)){(void)cmd;physicalMove(self,identifier,parent,name?:storageURL(self,identifier).lastPathComponent,completion);}
static void physicalDelete(id self,SEL cmd,id identifier,void(^completion)(NSError *)){
 (void)cmd;@synchronized(NSFileManager.class){NSURL *root=storageRoot(self),*url=storageURL(self,identifier);NSError *error=nil;
 if(!url||storageApplicationRoot(url)||[identifier isEqual:NSFileProviderRootContainerItemIdentifier]||[identifier isEqual:NSFileProviderTrashContainerItemIdentifier]){completion(storageError(NSFileProviderErrorNoSuchItem));return;}
 NSString *parent=[storageItem(self,url,NULL) parentItemIdentifier];BOOL trashed=storageTrashRecord(root,url)!=nil;
 if(![NSFileManager.defaultManager removeItemAtURL:url error:&error]){completion(error);return;}
 if(trashed){NSMutableDictionary *index=storageTrashIndex(root,NULL);[index removeObjectForKey:identifier];storageSaveTrash(root,index,NULL);rmdir(url.URLByDeletingLastPathComponent.fileSystemRepresentation);}
 completion(nil);storageSignal(parent?:NSFileProviderRootContainerItemIdentifier);
 }
}
static void physicalImport(id self,SEL cmd,NSURL *source,id parent,void(^completion)(id,NSError *)){(void)cmd;NSURL *directory=storageURL(self,parent);NSError *error=nil;if(!directory||[parent isEqual:NSFileProviderTrashContainerItemIdentifier]||storageIsTrashURL(storageRoot(self),directory)||!validStorageName(source.lastPathComponent)){completion(nil,storageError(NSFileProviderErrorNoSuchItem));return;}NSURL *url=[directory URLByAppendingPathComponent:source.lastPathComponent];BOOL scoped=[source startAccessingSecurityScopedResource];BOOL ok=[NSFileManager.defaultManager copyItemAtURL:source toURL:url error:&error];if(scoped)[source stopAccessingSecurityScopedResource];if(!ok)error=storageOperationError(self,url,error);id item=ok?storageItem(self,url,&error):nil;completion(item,error);if(item)storageSignal([item parentItemIdentifier]);}
static void physicalProvide(id self,SEL cmd,NSURL *url,void(^completion)(NSError *)){(void)cmd;completion(storageID(storageRoot(self),url)&&[NSFileManager.defaultManager fileExistsAtPath:url.path]?nil:storageError(NSFileProviderErrorNoSuchItem));}
static id physicalFetchContents(id self,SEL cmd,id identifier,id version,void(^completion)(NSURL *,id,NSError *)){
 (void)cmd;(void)version;NSURL *url=storageURL(self,identifier);NSError *error=nil;id item=storageItem(self,url,&error);completion(item?url:nil,item,error);NSProgress *progress=[NSProgress progressWithTotalUnitCount:1];progress.completedUnitCount=1;return progress;
}
#include "files_trash_actions.h"
#include "files_item_metadata_actions.h"
static void storageHook(Class cls,const char *selector,IMP replacement){Method method=class_getInstanceMethod(cls,sel_registerName(selector));if(method&&!class_addMethod(cls,sel_registerName(selector),replacement,method_getTypeEncoding(method)))method_setImplementation(method,replacement);}
static void installPhysicalStorage(Class cls){
 storageHook(cls,"setLastUsedDate:forItemIdentifier:completionHandler:",(IMP)physicalSetLastUsed);storageHook(cls,"setTagData:forItemIdentifier:completionHandler:",(IMP)physicalSetTagData);storageHook(cls,"setFavoriteRank:forItemIdentifier:completionHandler:",(IMP)physicalSetFavorite);
 storageHook(cls,"trashItemWithIdentifier:completionHandler:",(IMP)physicalTrash);storageHook(cls,"untrashItemWithIdentifier:toParentItemIdentifier:completionHandler:",(IMP)physicalUntrash);
 storageHook(cls,"itemForIdentifier:error:",(IMP)physicalItem);storageHook(cls,"URLForItemWithPersistentIdentifier:",(IMP)physicalURL);storageHook(cls,"persistentIdentifierForItemAtURL:",(IMP)physicalID);storageHook(cls,"enumeratorForContainerItemIdentifier:error:",(IMP)physicalEnumerator);
 storageHook(cls,"createDirectoryWithName:inParentItemIdentifier:completionHandler:",(IMP)physicalCreate);storageHook(cls,"renameItemWithIdentifier:toName:completionHandler:",(IMP)physicalRename);storageHook(cls,"reparentItemWithIdentifier:toParentItemWithIdentifier:newName:completionHandler:",(IMP)physicalReparent);storageHook(cls,"deleteItemWithIdentifier:completionHandler:",(IMP)physicalDelete);storageHook(cls,"importDocumentAtURL:toParentItemIdentifier:completionHandler:",(IMP)physicalImport);storageHook(cls,"startProvidingItemAtURL:completionHandler:",(IMP)physicalProvide);
 storageHook(cls,"fetchContentsForItemWithIdentifier:version:completionHandler:",(IMP)physicalFetchContents);storageHook(cls,"providePlaceholderAtURL:completionHandler:",(IMP)physicalProvide);
}
