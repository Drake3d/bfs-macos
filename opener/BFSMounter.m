// SPDX-License-Identifier: MIT
//
// BFS Mounter: opens disk images from Finder. An image with BFS volumes is
// mounted with bfs-macos and shown in Finder; any other image is passed on to
// DiskImageMounter, so the app can be made the default for .iso and .img.

#import <Cocoa/Cocoa.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include <sys/mount.h>


static NSString* const kDiskImageMounter
	= @"/System/Library/CoreServices/DiskImageMounter.app";

// How long to wait for the server of a volume that was just unmounted to quit.
// It normally takes a second or two.
static const NSTimeInterval kServerQuitTimeout = 6;


static BOOL
is_mounted(NSString* directory)
{
	// Does not ask the file systems themselves, which could block.
	struct statfs* mounts;
	int count = getmntinfo_r_np(&mounts, MNT_NOWAIT);
	if (count <= 0)
		return NO;

	BOOL found = NO;
	for (int i = 0; i < count && !found; i++) {
		found = strcmp(mounts[i].f_mntonname, directory.UTF8String) == 0
			&& strcmp(mounts[i].f_fstypename, "nfs") == 0;
	}
	free(mounts);
	return found;
}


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
//! A server without a mount is either still starting or about to quit, which
//! is returned in _changing.
- (NSString*)mountPointOf:(NSString*)path partition:(NSString*)partition
	changing:(BOOL*)_changing
{
	*_changing = NO;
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
		if (!isDirectory.boolValue)
			continue;
		if (is_mounted(directory))
			return directory;
		*_changing = YES;
	}
	return nil;
}


//! As above, but waits for a server that is starting or quitting. Its
//! directory must not be used again before it is gone.
- (NSString*)mountPointOf:(NSString*)path partition:(NSString*)partition
{
	NSDate* timeout = [NSDate dateWithTimeIntervalSinceNow:kServerQuitTimeout];
	while (true) {
		BOOL changing;
		NSString* directory = [self mountPointOf:path partition:partition
			changing:&changing];
		if (directory != nil || !changing || timeout.timeIntervalSinceNow <= 0)
			return directory;
		[NSThread sleepForTimeInterval:0.2];
	}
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


- (NSArray<NSURL*>*)chooseWithMessage:(NSString*)message
	directories:(BOOL)directories
{
	NSOpenPanel* panel = [NSOpenPanel openPanel];
	panel.message = message;
	panel.canChooseDirectories = directories;
	panel.allowsMultipleSelection = !directories;
	if (directories) {
		panel.directoryURL = [NSURL fileURLWithPath:
			[NSHomeDirectory() stringByAppendingPathComponent:@"BFS"]];
	}
	[NSApp activateIgnoringOtherApps:YES];
	return [panel runModal] == NSModalResponseOK ? panel.URLs : @[];
}


- (void)saveLogs
{
	NSURL* source = [self chooseWithMessage:@"Choose a mounted BFS volume, or "
		"a disk image, to save its logs to a folder on the desktop."
		directories:YES].firstObject;
	if (source == nil)
		return;

	Result* result = [self run:@[@"logs", source.path]];
	NSString* directory = nil;
	for (NSString* line in [result.output componentsSeparatedByString:@"\n"]) {
		NSRange range = [line rangeOfString:@" files to "];
		if ([line hasPrefix:@"Saved "] && range.location != NSNotFound)
			directory = [line substringFromIndex:NSMaxRange(range)];
	}
	if (result.status != 0 || directory == nil) {
		NSAlert* alert = [[NSAlert alloc] init];
		alert.alertStyle = NSAlertStyleWarning;
		alert.messageText = @"The logs could not be saved.";
		alert.informativeText = result.error;
		[alert runModal];
		return;
	}

	[[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:
		@[[NSURL fileURLWithPath:directory]]];
	NSAlert* alert = [[NSAlert alloc] init];
	alert.messageText = @"The logs are in a folder on the desktop.";
	NSString* advice = @"Look through them before you give them to others: "
		"logs can have names of networks, devices and files in them.";
	alert.informativeText = result.error.length == 0 ? advice
		: [NSString stringWithFormat:@"%@\n\nNot everything could be "
			"saved:\n%@", advice, result.error.length > 600
				? [result.error substringToIndex:600] : result.error];
	[NSApp activateIgnoringOtherApps:YES];
	[alert runModal];
}


- (void)showStartWindow
{
	NSAlert* alert = [[NSAlert alloc] init];
	alert.messageText = @"BFS Mounter";
	alert.informativeText = @"Opens disk images with volumes of BeOS, Haiku "
		"and RenkuOS, read-only.\n\nUSB sticks are opened when you connect "
		"them, if that part is installed. If macOS offers to initialize one, "
		"choose Ignore: Initialize is for erasing it.";
	[alert addButtonWithTitle:@"Open Image\u2026"];
	[alert addButtonWithTitle:@"Save Logs\u2026"];
	[alert addButtonWithTitle:@"Help"];
	[alert addButtonWithTitle:@"Quit"].keyEquivalent = @"\e";
	[NSApp activateIgnoringOtherApps:YES];

	NSModalResponse response = [alert runModal];
	if (response == NSAlertFirstButtonReturn) {
		for (NSURL* url in [self chooseWithMessage:@"Choose a disk image with "
				"a BFS volume (BeOS, Haiku, RenkuOS)." directories:NO]) {
			[self openImage:url.path];
		}
	} else if (response == NSAlertSecondButtonReturn) {
		[self saveLogs];
	} else if (response == NSAlertThirdButtonReturn) {
		NSURL* help = [[NSBundle mainBundle] URLForResource:@"Help"
			withExtension:@"html"];
		if (help != nil)
			[[NSWorkspace sharedWorkspace] openURL:help];
	}
}


- (void)applicationDidFinishLaunching:(NSNotification*)notification
{
	// Files given at launch arrive before this.
	dispatch_async(dispatch_get_main_queue(), ^{
		if (self->fOpenedFiles)
			return;
		[self showStartWindow];
		[NSApp terminate:nil];
	});
}

@end


//! For the installer: makes this app, or the one of macOS, the default for .iso.
static int
set_iso_default(BOOL own)
{
	NSURL* app = own ? [NSBundle mainBundle].bundleURL
		: [NSURL fileURLWithPath:kDiskImageMounter];
	__block int status = -1;
	[[NSWorkspace sharedWorkspace] setDefaultApplicationAtURL:app
		toOpenContentType:[UTType typeWithIdentifier:@"public.iso-image"]
		completionHandler:^(NSError* error) {
			if (error != nil) {
				fprintf(stderr, "%s\n",
					error.localizedDescription.UTF8String);
			}
			dispatch_async(dispatch_get_main_queue(), ^{
				status = error == nil ? 0 : 1;
			});
		}];
	NSDate* timeout = [NSDate dateWithTimeIntervalSinceNow:60];
	while (status < 0 && timeout.timeIntervalSinceNow > 0) {
		[[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
			beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
	}
	return status == 0 ? 0 : 1;
}


int
main(int argc, const char** argv)
{
	@autoreleasepool {
		if (argc == 2 && strcmp(argv[1], "--is-iso-default") == 0) {
			NSURL* app = [[NSWorkspace sharedWorkspace]
				URLForApplicationToOpenContentType:
					[UTType typeWithIdentifier:@"public.iso-image"]];
			// This copy, there can be others.
			return [app.path isEqualToString:[NSBundle mainBundle].bundlePath]
				? 0 : 1;
		}
		if (argc == 2 && strcmp(argv[1], "--iso-default") == 0)
			return set_iso_default(YES);
		if (argc == 2 && strcmp(argv[1], "--no-iso-default") == 0)
			return set_iso_default(NO);

		NSApplication* application = [NSApplication sharedApplication];
		Mounter* mounter = [[Mounter alloc] init];
		application.delegate = mounter;
		[application run];
	}
	return 0;
}
