/* Recover Safari's completed local downloads without changing its history or
 * temporary files. A journal prevents deleted exports from reappearing. */
static void materializeSafariDownloads(id provider){
 static NSDate *lastCheck;
 @synchronized(NSFileManager.class){
  if(lastCheck&&-[lastCheck timeIntervalSinceNow]<5)return;
  [lastCheck release];lastCheck=[[NSDate date] retain];
  NSFileManager *fm=NSFileManager.defaultManager;
  NSURL *root=storageRoot(provider);
  NSString *journalPath=[[root.URLByDeletingLastPathComponent.path stringByAppendingPathComponent:@"Library"] stringByAppendingPathComponent:@"HakiOSCompletedDownloads.plist"];
  NSMutableDictionary *journal=[NSMutableDictionary dictionaryWithContentsOfFile:journalPath]?:[NSMutableDictionary dictionary];
  BOOL changed=NO;
  NSString *applications=@"/var/mobile/Containers/Data/Application";
  for(NSString *uuid in [fm contentsOfDirectoryAtPath:applications error:NULL]){
   NSString *container=[applications stringByAppendingPathComponent:uuid];
   NSDictionary *metadata=[NSDictionary dictionaryWithContentsOfFile:[container stringByAppendingPathComponent:@".com.apple.mobile_container_manager.metadata.plist"]];
   if(![metadata[@"MCMMetadataIdentifier"] isEqual:@"com.apple.mobilesafari"])continue;
   NSString *directory=[container stringByAppendingPathComponent:@"Library/Safari/Downloads"];
   NSDictionary *history=[NSDictionary dictionaryWithContentsOfFile:[directory stringByAppendingPathComponent:@"Downloads.plist"]];
   for(NSDictionary *entry in history[@"DownloadHistory"]){
    NSString *identifier=entry[@"Identifier"],*relative=entry[@"Path"];
    if(![identifier isKindOfClass:NSString.class]||!identifier.length||journal[identifier]||![relative isKindOfClass:NSString.class]||![relative hasPrefix:@"Library/Safari/Downloads/"]||[entry[@"State"] integerValue]!=4)continue;
    NSURL *source=[[NSURL fileURLWithPath:[container stringByAppendingPathComponent:relative]] URLByResolvingSymlinksInPath];
    NSString *allowed=[[NSURL fileURLWithPath:directory] URLByResolvingSymlinksInPath].path;
    if(![source.path hasPrefix:[allowed stringByAppendingString:@"/"]])continue;
    struct stat st;if(lstat(source.fileSystemRepresentation,&st)||!S_ISREG(st.st_mode))continue;
    long long loaded=[entry[@"BytesLoaded"] longLongValue],expected=[entry[@"BytesExpected"] longLongValue];
    if(loaded<0||st.st_size!=loaded||(expected>0&&expected!=loaded))continue;
    NSURL *downloads=[root URLByAppendingPathComponent:@"下载" isDirectory:YES];
    if(![fm createDirectoryAtURL:downloads withIntermediateDirectories:YES attributes:nil error:NULL])continue;
    struct stat downloadsStat;if(lstat(downloads.fileSystemRepresentation,&downloadsStat)||!S_ISDIR(downloadsStat.st_mode)||![downloads.URLByResolvingSymlinksInPath.path hasPrefix:[root.path stringByAppendingString:@"/"]])continue;
    NSString *name=source.lastPathComponent;NSURL *destination=[downloads URLByAppendingPathComponent:name];
    for(unsigned suffix=2;[fm fileExistsAtPath:destination.path]&&suffix<10000;suffix++){
     NSString *extension=name.pathExtension,*stem=extension.length?name.stringByDeletingPathExtension:name;
     NSString *candidate=[NSString stringWithFormat:@"%@ (%u)%@%@",stem,suffix,extension.length?@".":@"",extension];
     destination=[downloads URLByAppendingPathComponent:candidate];
    }
    NSError *error=nil;if([fm copyItemAtURL:source toURL:destination error:&error]){
     NSDictionary *attributes=[fm attributesOfItemAtPath:destination.path error:NULL];
     if([attributes[NSFileSize] longLongValue]==loaded){journal[identifier]=destination.lastPathComponent;changed=YES;}
    }
   }
  }
  if(changed){[fm createDirectoryAtPath:journalPath.stringByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:NULL];[journal writeToFile:journalPath atomically:YES];}
 }
}
