/* Recently Deleted is outside the visible root and has a durable move journal. */
static NSURL *storageTrashRoot(NSURL *root){
 return [[root.URLByDeletingLastPathComponent URLByAppendingPathComponent:@"Library" isDirectory:YES] URLByAppendingPathComponent:@"HakiOSTrash" isDirectory:YES];
}
static BOOL storageEnsureTrash(NSURL *root,NSError **error){
 NSArray *directories=@[storageTrashRoot(root).URLByDeletingLastPathComponent,storageTrashRoot(root),[storageTrashRoot(root) URLByAppendingPathComponent:@"items" isDirectory:YES]];
 for(NSURL *directory in directories){struct stat attributes;
  if(lstat(directory.fileSystemRepresentation,&attributes)==0){if(!S_ISDIR(attributes.st_mode)){if(error)*error=[NSError errorWithDomain:NSCocoaErrorDomain code:NSFileWriteNoPermissionError userInfo:nil];return NO;}}
  else if(![NSFileManager.defaultManager createDirectoryAtURL:directory withIntermediateDirectories:NO attributes:@{NSFilePosixPermissions:@0700} error:error])return NO;
 }
 return YES;
}
static NSMutableDictionary *storageTrashIndex(NSURL *root,NSError **error){
 NSURL *url=[storageTrashRoot(root) URLByAppendingPathComponent:@"index.plist"];
 NSError *failure=nil;NSData *data=[NSData dataWithContentsOfURL:url options:0 error:&failure];
 if(!data){if([failure.domain isEqual:NSCocoaErrorDomain]&&failure.code==NSFileReadNoSuchFileError)return [NSMutableDictionary dictionary];if(error)*error=failure;return nil;}
 id value=[NSPropertyListSerialization propertyListWithData:data options:NSPropertyListMutableContainers format:NULL error:error];
 if(![value isKindOfClass:NSDictionary.class]||![value[@"version"] isEqual:@1]||![value[@"items"] isKindOfClass:NSDictionary.class]){if(error)*error=[NSError errorWithDomain:NSCocoaErrorDomain code:NSFileReadCorruptFileError userInfo:nil];return nil;}
 return [[value[@"items"] mutableCopy] autorelease];
}
static BOOL storageSaveTrash(NSURL *root,NSDictionary *items,NSError **error){
 if(!storageEnsureTrash(root,error))return NO;
 NSData *data=[NSPropertyListSerialization dataWithPropertyList:@{@"version":@1,@"items":items} format:NSPropertyListBinaryFormat_v1_0 options:0 error:error];
 return data&&[data writeToURL:[storageTrashRoot(root) URLByAppendingPathComponent:@"index.plist"] options:NSDataWritingAtomic error:error];
}
static NSURL *storageTrashPayload(NSURL *root,NSDictionary *record){
 if(![record isKindOfClass:NSDictionary.class])return nil;
 NSString *token=record[@"token"],*name=record[@"name"];
 if(![token isKindOfClass:NSString.class]||![[[NSUUID alloc] initWithUUIDString:token] autorelease]||![name isKindOfClass:NSString.class]||!name.length||![name isEqual:name.lastPathComponent]||[name isEqual:@"."]||[name isEqual:@".."])return nil;
 NSURL *items=[storageTrashRoot(root) URLByAppendingPathComponent:@"items" isDirectory:YES];
 NSURL *url=[[items URLByAppendingPathComponent:token isDirectory:YES] URLByAppendingPathComponent:name];
 if(![url.URLByResolvingSymlinksInPath.path hasPrefix:[items.URLByResolvingSymlinksInPath.path stringByAppendingString:@"/"]])return nil;
 return url;
}
static NSDictionary *storageTrashRecord(NSURL *root,NSURL *url){
 NSString *path=url.URLByResolvingSymlinksInPath.path;
 for(NSDictionary *record in storageTrashIndex(root,NULL).allValues){NSURL *payload=storageTrashPayload(root,record);if(payload&&[payload.URLByResolvingSymlinksInPath.path isEqual:path])return record;}
 return nil;
}
static BOOL storageIsTrashURL(NSURL *root,NSURL *url){
 NSString *path=url.URLByResolvingSymlinksInPath.path;
 for(NSDictionary *record in storageTrashIndex(root,NULL).allValues){NSString *base=storageTrashPayload(root,record).URLByResolvingSymlinksInPath.path;if(base&&([base isEqual:path]||[path hasPrefix:[base stringByAppendingString:@"/"]]))return YES;}
 return NO;
}
static NSArray *storageTrashURLs(NSURL *root,NSError **error){
 NSDictionary *records=storageTrashIndex(root,error);if(!records)return nil;NSMutableArray *urls=[NSMutableArray array];
 for(NSDictionary *record in records.allValues){NSURL *url=storageTrashPayload(root,record);struct stat attributes;if(url&&lstat(url.fileSystemRepresentation,&attributes)==0&&(S_ISDIR(attributes.st_mode)||S_ISREG(attributes.st_mode)))[urls addObject:url];}
 return urls;
}
static void storagePurgeExpiredTrash(NSURL *root){
 @synchronized(NSFileManager.class){NSMutableDictionary *index=storageTrashIndex(root,NULL);BOOL changed=NO;
  for(NSString *identifier in [[index.allKeys copy] autorelease]){NSDictionary *record=index[identifier];if(![record isKindOfClass:NSDictionary.class])continue;NSDate *deleted=record[@"deleted"],*birth=record[@"birth"];
   if(![deleted isKindOfClass:NSDate.class]||![birth isKindOfClass:NSDate.class]||-[deleted timeIntervalSinceNow]<30*24*60*60)continue;
   NSURL *url=storageTrashPayload(root,record);struct stat attributes;if(!url||lstat(url.fileSystemRepresentation,&attributes)||(!S_ISREG(attributes.st_mode)&&!S_ISDIR(attributes.st_mode)))continue;
   NSString *actual=[NSString stringWithFormat:@"hfsxid:%llx:%x",(unsigned long long)attributes.st_ino,attributes.st_gen];NSDictionary *metadata=[NSFileManager.defaultManager attributesOfItemAtPath:url.path error:NULL];
   if(![actual isEqual:identifier]||![birth isEqual:metadata[NSFileCreationDate]])continue;
   if([NSFileManager.defaultManager removeItemAtURL:url error:NULL]){[index removeObjectForKey:identifier];changed=YES;rmdir(url.URLByDeletingLastPathComponent.fileSystemRepresentation);}
  }
  if(changed)storageSaveTrash(root,index,NULL);
 }
}
