static void storageUpdateItemMetadata(id provider,id identifier,NSString *key,id value,void(^completion)(id,NSError *)){
 @synchronized(NSFileManager.class){NSURL *root=storageRoot(provider),*url=storageURL(provider,identifier);NSError *error=nil;
  if(!url||[identifier isEqual:NSFileProviderTrashContainerItemIdentifier]||storageIsTrashURL(root,url)){completion(nil,storageError(NSFileProviderErrorNoSuchItem));return;}
  NSMutableDictionary *index=storageMetadataIndex(root,&error);if(!index){completion(nil,error);return;}
  id prior=index[identifier];NSMutableDictionary *record=[prior isKindOfClass:NSDictionary.class]?[[prior mutableCopy] autorelease]:[NSMutableDictionary dictionary];
  NSDate *birth=[NSFileManager.defaultManager attributesOfItemAtPath:url.path error:NULL][NSFileCreationDate];
  if(![record[@"birth"] isEqual:birth])[record removeAllObjects];if(birth)record[@"birth"]=birth;
  if(value)record[key]=value;else [record removeObjectForKey:key];
  if(record.count)index[identifier]=record;else [index removeObjectForKey:identifier];
  if(!storageEnsureTrash(root,&error)){completion(nil,error);return;}
  NSData *data=[NSPropertyListSerialization dataWithPropertyList:index format:NSPropertyListBinaryFormat_v1_0 options:0 error:&error];
  NSURL *metadata=[storageTrashRoot(root).URLByDeletingLastPathComponent URLByAppendingPathComponent:@"HakiOSFileMetadata.plist"];
  if(!data||![data writeToURL:metadata options:NSDataWritingAtomic error:&error]){completion(nil,error);return;}
  id item=storageItem(provider,url,&error);completion(item,error);if(item)storageSignal([item parentItemIdentifier]);
 }
}
static void physicalSetLastUsed(id self,SEL selector,NSDate *value,id identifier,void(^completion)(id,NSError *)){(void)selector;storageUpdateItemMetadata(self,identifier,@"lastUsed",value,completion);}
static void physicalSetTagData(id self,SEL selector,NSData *value,id identifier,void(^completion)(id,NSError *)){(void)selector;storageUpdateItemMetadata(self,identifier,@"tags",value,completion);}
static void physicalSetFavorite(id self,SEL selector,NSNumber *value,id identifier,void(^completion)(id,NSError *)){(void)selector;storageUpdateItemMetadata(self,identifier,@"favorite",value,completion);}
