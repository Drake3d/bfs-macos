// SPDX-License-Identifier: MIT
//
// BFS Mounter: opens disk images from Finder. An image with BFS volumes is
// mounted with bfs-macos and shown in Finder; any other image is passed on to
// DiskImageMounter, so the app can be made the default for .iso and .img.

#import <Cocoa/Cocoa.h>


static NSString* const kDiskImageMounter
	= @"/System/Library/CoreServices/DiskImageMounter.app";


@interface Result : NSObject
@property int status;
@property (copy) NSString* output;
@property (copy) NSString* error;
@end

@implementation Result
@end


@interface Mounter : NSObject <NSApplicationDelegate>
@end


@implementation Mounter {
	BOOL fOpenedFiles;
}


- (NSString*)tool
{
	return [[NSBundle mainBundle] pathForAuxiliaryExecutable:@"bfs-macos"];
}


- (Result*)run:(NSArray<NSString*>*)arguments
{
	NSTask* task = [[NSTask alloc] init];
	task.executableURL = [NSURL fileURLWithPath:[self tool]];
	task.arguments = arguments;
	NSPipe* output = [NSPipe pipe];
	NSPipe* error = [NSPipe pipe];
	task.standardOutput = output;
	task.standardError = error;
	task.standardInput = [NSFileHandle fileHandleWithNullDevice];

	Result* result = [[Result alloc] init];
	NSError* launchError = nil;
	if (![task launchAndReturnError:&launchError]) {
		result.status = -1;
		result.output = @"";
		result.error = launchError.localizedDescription;
		return result;
	}
	// Read both before waiting, so that a full pipe cannot block the tool.
	NSData* outputData = [output.fileHandleForReading readDataToEndOfFile];
	NSData* errorData = [error.fileHandleForReading readDataToEndOfFile];
	[task waitUntilExit];

	result.status = task.terminationStatus;
	result.output = [[NSString alloc] initWithData:outputData
		encoding:NSUTF8StringEncoding] ?: @"";
	result.error = [[[NSString alloc] initWithData:errorData
		encoding:NSUTF8StringEncoding] ?: @""
		stringByReplacingOccurrencesOfString:@"bfs-macos: " withString:@""];
	return result;
}


- (void)showProblem:(NSString*)problem forFile:(NSString*)path
{
	NSAlert* alert = [[NSAlert alloc] init];
	alert.alertStyle = NSAlertStyleWarning;
	alert.messageText = [NSString stringWithFormat:@"\u201c%@\u201d could not "
		"be opened.", path.lastPathComponent];
	alert.informativeText = [problem stringByTrimmingCharactersInSet:
		[NSCharacterSet whitespaceAndNewlineCharacterSet]];
	[NSApp activateIgnoringOtherApps:YES];
	[alert runModal];
}


//! The partitions of the BFS volumes of an image ("-" for a bare volume),
//! empty if it has none, nil if it cannot be read.
- (NSArray<NSString*>*)partitionsOf:(NSString*)path problem:(NSString**)problem
{
	Result* result = [self run:@[@"list", path]];
	if (result.status != 0
		&& [result.error hasPrefix:@"there is no BFS volume on"]) {
		return @[];
	}
	if (result.status != 0) {
		*problem = result.error;
		return nil;
	}
	NSMutableArray* partitions = [NSMutableArray array];
	NSArray* lines = [result.output componentsSeparatedByString:@"\n"];
	for (NSUInteger i = 1; i < lines.count; i++) {
		NSArray* fields = [[lines[i] stringByTrimmingCharactersInSet:
			[NSCharacterSet whitespaceCharacterSet]]
			componentsSeparatedByCharactersInSet:
				[NSCharacterSet whitespaceCharacterSet]];
		if ([fields.firstObject length] > 0)
			[partitions addObject:fields.firstObject];
	}
	return partitions;
}


//! Where a volume of the image is mounted already, if it is: its server runs
//! as "bfs-macos _serve <image> <partition> <owner> <group> <directory>".
- (NSString*)mountPointOf:(NSString*)path partition:(NSString*)partition
{
	NSTask* task = [[NSTask alloc] init];
	task.executableURL = [NSURL fileURLWithPath:@"/bin/ps"];
	task.arguments = @[@"-x", @"-o", @"args="];
	NSPipe* output = [NSPipe pipe];
	task.standardOutput = output;
	if (![task launchAndReturnError:nil])
		return nil;
	NSData* data = [output.fileHandleForReading readDataToEndOfFile];
	[task waitUntilExit];
	NSString* processes = [[NSString alloc] initWithData:data
		encoding:NSUTF8StringEncoding];

	NSString* number = [partition isEqualToString:@"-"] ? @"0" : partition;
	NSString* prefix = [NSString stringWithFormat:@"%@ _serve %@ %@ ",
		[self tool], path, number];
	for (NSString* line in [processes componentsSeparatedByString:@"\n"]) {
		if (![line hasPrefix:prefix])
			continue;
		// skip the owner and the group
		NSArray* rest = [[line substringFromIndex:prefix.length]
			componentsSeparatedByString:@" "];
		if (rest.count < 3)
			continue;
		NSString* directory = [[rest subarrayWithRange:
			NSMakeRange(2, rest.count - 2)] componentsJoinedByString:@" "];
		NSNumber* isDirectory = nil;
		NSURL* url = [NSURL fileURLWithPath:directory];
		[url getResourceValue:&isDirectory forKey:NSURLIsDirectoryKey
			error:nil];
		if (isDirectory.boolValue)
			return directory;
	}
	return nil;
}


- (void)openImage:(NSString*)path
{
	char resolved[PATH_MAX];
	if (realpath(path.fileSystemRepresentation, resolved) != NULL)
		path = [NSString stringWithUTF8String:resolved];

	NSString* problem = nil;
	NSArray<NSString*>* partitions = [self partitionsOf:path problem:&problem];
	if (partitions == nil) {
		[self showProblem:problem forFile:path];
		return;
	}
	if (partitions.count == 0) {
		// Not BFS: what Finder would have done without this app
		// Wait until it has the file: the app quits when it is done.
		NSWorkspaceOpenConfiguration* configuration
			= [NSWorkspaceOpenConfiguration configuration];
		__block BOOL done = NO;
		__block NSError* openError = nil;
		[[NSWorkspace sharedWorkspace] openURLs:@[[NSURL fileURLWithPath:path]]
			withApplicationAtURL:[NSURL fileURLWithPath:kDiskImageMounter]
			configuration:configuration
			completionHandler:^(NSRunningApplication* application,
				NSError* error) {
				dispatch_async(dispatch_get_main_queue(), ^{
					openError = error;
					done = YES;
				});
			}];
		while (!done) {
			[[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
				beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
		}
		if (openError != nil)
			[self showProblem:openError.localizedDescription forFile:path];
		return;
	}

	for (NSString* partition in partitions) {
		NSString* directory = [self mountPointOf:path partition:partition];
		if (directory == nil) {
			NSMutableArray* arguments = [NSMutableArray arrayWithObject:@"mount"];
			if (partitions.count > 1)
				[arguments addObjectsFromArray:@[@"-p", partition]];
			[arguments addObject:path];
			Result* result = [self run:arguments];
			if (result.status != 0) {
				[self showProblem:result.error forFile:path];
				continue;
			}
			for (NSString* line in
					[result.output componentsSeparatedByString:@"\n"]) {
				if ([line hasPrefix:@"Mounted at "])
					directory = [line substringFromIndex:11];
			}
			if (result.error.length > 0) {
				// warnings, such as a journal that could not be replayed
				[self showProblem:result.error forFile:path];
			}
		}
		if (directory != nil) {
			[[NSWorkspace sharedWorkspace]
				openURL:[NSURL fileURLWithPath:directory]];
		}
	}
}


- (void)application:(NSApplication*)application
	openURLs:(NSArray<NSURL*>*)urls
{
	fOpenedFiles = YES;
	for (NSURL* url in urls) {
		if (url.isFileURL)
			[self openImage:url.path];
	}
	[NSApp terminate:nil];
}


- (void)applicationDidFinishLaunching:(NSNotification*)notification
{
	// Files given at launch arrive before this; started on its own, the app
	// asks for an image.
	dispatch_async(dispatch_get_main_queue(), ^{
		if (self->fOpenedFiles)
			return;
		NSOpenPanel* panel = [NSOpenPanel openPanel];
		panel.message = @"Choose a disk image with a BFS volume (BeOS, Haiku, "
			"RenkuOS).";
		panel.prompt = @"Open";
		panel.allowsMultipleSelection = YES;
		[NSApp activateIgnoringOtherApps:YES];
		if ([panel runModal] == NSModalResponseOK) {
			for (NSURL* url in panel.URLs)
				[self openImage:url.path];
		}
		[NSApp terminate:nil];
	});
}

@end


int
main(int argc, const char** argv)
{
	@autoreleasepool {
		NSApplication* application = [NSApplication sharedApplication];
		Mounter* mounter = [[Mounter alloc] init];
		application.delegate = mounter;
		[application run];
	}
	return 0;
}
