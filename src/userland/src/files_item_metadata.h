/* Native Recents, Tags and Favorites metadata, keyed by the stable item ID. */
static NSMutableDictionary *storageMetadataIndex(NSURL *root,NSError **error){
 NSURL *url=[storageTrashRoot(root).URLByDeletingLastPathComponent URLByAppendingPathComponent:@"HakiOSFileMetadata.plist"];
 NSError *failure=nil;NSData *data=[NSData dataWithContentsOfURL:url options:0 error:&failure];
 if(!data){if([failure.domain isEqual:NSCocoaErrorDomain]&&failure.code==NSFileReadNoSuchFileError)return [NSMutableDictionary dictionary];if(error)*error=failure;return nil;}
 id value=[NSPropertyListSerialization propertyListWithData:data options:NSPropertyListMutableContainers format:NULL error:error];
 if(![value isKindOfClass:NSDictionary.class]){if(error)*error=[NSError errorWithDomain:NSCocoaErrorDomain code:NSFileReadCorruptFileError userInfo:nil];return nil;}
 return [[value mutableCopy] autorelease];
}
static NSDictionary *storageItemMetadata(NSURL *root,NSString *identifier,NSDate *birth){
 id record=identifier?storageMetadataIndex(root,NULL)[identifier]:nil;
 if(![record isKindOfClass:NSDictionary.class]||![record[@"birth"] isEqual:birth])return @{};
 return record;
}
