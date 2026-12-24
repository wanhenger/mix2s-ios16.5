static void physicalTrash(id self,SEL selector,id identifier,void(^completion)(id,NSError *)){
 (void)selector;@synchronized(NSFileManager.class){
  NSURL *root=storageRoot(self),*source=storageURL(self,identifier);NSError *error=nil;
  if(!source||[identifier isEqual:NSFileProviderRootContainerItemIdentifier]||[identifier isEqual:NSFileProviderTrashContainerItemIdentifier]||storageApplicationRoot(source)){completion(nil,storageError(NSFileProviderErrorNoSuchItem));return;}
  if(storageTrashRecord(root,source)){id item=storageItem(self,source,&error);completion(item,error);return;}
  if(storageIsTrashURL(root,source)){completion(nil,storageError(NSFileProviderErrorNoSuchItem));return;}
  if(!storageEnsureTrash(root,&error)){completion(nil,error);return;}
  NSMutableDictionary *index=storageTrashIndex(root,&error);if(!index){completion(nil,error);return;}
  NSString *parent=storageID(root,source.URLByDeletingLastPathComponent);if(!parent){completion(nil,storageError(NSFileProviderErrorNoSuchItem));return;}
  NSMutableDictionary *record=[NSMutableDictionary dictionaryWithDictionary:@{@"token":NSUUID.UUID.UUIDString,@"name":source.lastPathComponent,@"parent":parent,@"deleted":NSDate.date}];
  NSDate *birth=[NSFileManager.defaultManager attributesOfItemAtPath:source.path error:NULL][NSFileCreationDate];if(birth)record[@"birth"]=birth;
  NSURL *destination=storageTrashPayload(root,record);
  if(!destination||![NSFileManager.defaultManager createDirectoryAtURL:destination.URLByDeletingLastPathComponent withIntermediateDirectories:NO attributes:@{NSFilePosixPermissions:@0700} error:&error]){completion(nil,error?:storageError(NSFileProviderErrorNoSuchItem));return;}
  index[identifier]=record;
  /* Persist the destination before moving. A crash can leave a harmless
   * pending record, but never an unjournaled moved document. */
  if(!storageSaveTrash(root,index,&error)){rmdir(destination.URLByDeletingLastPathComponent.fileSystemRepresentation);completion(nil,error);return;}
  if(![NSFileManager.defaultManager moveItemAtURL:source toURL:destination error:&error]){[index removeObjectForKey:identifier];storageSaveTrash(root,index,NULL);rmdir(destination.URLByDeletingLastPathComponent.fileSystemRepresentation);completion(nil,error);return;}
  id item=storageItem(self,destination,&error);completion(item,error);storageSignal(parent);storageSignal(NSFileProviderTrashContainerItemIdentifier);
 }
}
static void physicalUntrash(id self,SEL selector,id identifier,id requestedParent,void(^completion)(id,NSError *)){
 (void)selector;@synchronized(NSFileManager.class){
  NSURL *root=storageRoot(self);NSError *error=nil;NSMutableDictionary *index=storageTrashIndex(root,&error);NSDictionary *record=index[identifier];
  if(![record isKindOfClass:NSDictionary.class]){completion(nil,error?:storageError(NSFileProviderErrorNoSuchItem));return;}
  NSURL *source=record?storageTrashPayload(root,record):nil;NSString *parent=requestedParent?:record[@"parent"];NSURL *directory=parent?storageURL(self,parent):nil;
  if(!requestedParent&&(!directory||[parent isEqual:NSFileProviderTrashContainerItemIdentifier]||storageIsTrashURL(root,directory))){parent=NSFileProviderRootContainerItemIdentifier;directory=root;}
  if(!source||!directory||[parent isEqual:NSFileProviderTrashContainerItemIdentifier]||storageIsTrashURL(root,directory)){completion(nil,error?:storageError(NSFileProviderErrorNoSuchItem));return;}
  NSString *name=record[@"name"];NSURL *destination=[directory URLByAppendingPathComponent:name];
  if([NSFileManager.defaultManager fileExistsAtPath:destination.path]){completion(nil,[NSError fileProviderErrorForCollisionWithItem:storageItem(self,destination,NULL)]);return;}
  if(![NSFileManager.defaultManager moveItemAtURL:source toURL:destination error:&error]){completion(nil,error);return;}
  [index removeObjectForKey:identifier];storageSaveTrash(root,index,NULL);rmdir(source.URLByDeletingLastPathComponent.fileSystemRepresentation);
  id item=storageItem(self,destination,&error);completion(item,error);storageSignal(parent);storageSignal(NSFileProviderTrashContainerItemIdentifier);
 }
}
