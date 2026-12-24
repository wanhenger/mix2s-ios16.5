/* A legacy File Provider for the port's HFSX data volume. */
#import <Foundation/Foundation.h>
#import <FileProvider/FileProvider.h>
#include <objc/runtime.h>
#include <sys/stat.h>
#include <unistd.h>
#include "files_local_storage.h"
#include "files_app_metadata.h"
@interface HakiosFileProvider:NSFileProviderExtension
@end
@implementation HakiosFileProvider
+(void)load{installPhysicalStorage(self);installApplicationMetadata();}
@end
