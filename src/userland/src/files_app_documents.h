/* Only applications opting into Files document sharing appear as app folders. */
#include <dlfcn.h>
@interface NSObject (HakiosSharedDocuments)
+(id)defaultWorkspace;
-(NSArray *)allApplications;
-(NSURL *)bundleURL;
-(NSURL *)dataContainerURL;
-(NSString *)bundleIdentifier;
-(NSString *)localizedName;
@end
static NSDictionary *storageAppDocuments(void){
 static NSDictionary *catalogue;static NSDate *lastCheck;
 @synchronized(NSFileManager.class){
  if(catalogue&&lastCheck&&-[lastCheck timeIntervalSinceNow]<3)return [[catalogue retain] autorelease];
  dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices",RTLD_NOW);
  NSFileManager *fm=NSFileManager.defaultManager;NSMutableDictionary *updated=[NSMutableDictionary new];
  NSString *applications=@"/var/mobile/Containers/Data/Application";
  for(id application in [[NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace] allApplications]){
   NSDictionary *info=[NSDictionary dictionaryWithContentsOfURL:[[application bundleURL] URLByAppendingPathComponent:@"Info.plist"]];
   BOOL browser=[info[@"UISupportsDocumentBrowser"] boolValue];
   BOOL shared=[info[@"UIFileSharingEnabled"] boolValue]&&[info[@"LSSupportsOpeningDocumentsInPlace"] boolValue];
   if(!browser&&!shared)continue;
   NSString *bundle=[application bundleIdentifier];if(!bundle.length)continue;
   NSURL *container=[application dataContainerURL];
   if(!container){for(NSString *uuid in [fm contentsOfDirectoryAtPath:applications error:NULL]){NSString *path=[applications stringByAppendingPathComponent:uuid];NSDictionary *metadata=[NSDictionary dictionaryWithContentsOfFile:[path stringByAppendingPathComponent:@".com.apple.mobile_container_manager.metadata.plist"]];if([metadata[@"MCMMetadataIdentifier"] isEqual:bundle]){container=[NSURL fileURLWithPath:path];break;}}}
   if(!container)continue;
   NSURL *requested=[container URLByAppendingPathComponent:@"Documents" isDirectory:YES];
   struct stat requestedAttributes;if(lstat(requested.fileSystemRepresentation,&requestedAttributes)||!S_ISDIR(requestedAttributes.st_mode))continue;
   NSURL *documents=requested.URLByResolvingSymlinksInPath;
   if(![documents.path isEqual:[container.URLByResolvingSymlinksInPath.path stringByAppendingPathComponent:@"Documents"]])continue;
   NSString *base=[NSURL fileURLWithPath:applications].URLByResolvingSymlinksInPath.path;
   if(![documents.path hasPrefix:[base stringByAppendingString:@"/"]])continue;
   struct stat attributes,home;if(lstat(documents.fileSystemRepresentation,&attributes)||!S_ISDIR(attributes.st_mode)||stat("/var/mobile",&home)||attributes.st_dev!=home.st_dev)continue;
   NSString *name=[application localizedName]?:info[@"CFBundleDisplayName"]?:info[@"CFBundleName"]?:bundle;
   updated[bundle]=@{@"url":documents,@"bundle":bundle,@"name":name};
  }
  [catalogue release];catalogue=updated;[lastCheck release];lastCheck=[[NSDate date] retain];
  return [[catalogue retain] autorelease];
 }
}
static NSDictionary *storageApplicationRoot(NSURL *url){
 NSString *path=url.URLByResolvingSymlinksInPath.path;
 for(NSDictionary *application in storageAppDocuments().allValues)if([path isEqual:[application[@"url"] path]])return application;
 return nil;
}
static BOOL storageIsPublicDocument(NSURL *url){
 NSString *path=url.URLByResolvingSymlinksInPath.path;
 for(NSDictionary *application in storageAppDocuments().allValues){NSString *base=[application[@"url"] path];if([path isEqual:base]||[path hasPrefix:[base stringByAppendingString:@"/"]])return YES;}
 return NO;
}
