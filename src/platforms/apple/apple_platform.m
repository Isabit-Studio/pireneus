// What macOS needs beyond SDL : the few platform functions SDL has no equivalent for (see
// src/platforms/sdl/sdl_platform_paths.c for the other platforms'). Objective-C without ARC.

#import <Foundation/Foundation.h>

#include "platforms/platforms_paths.h"

// The Finder's trash, through the Foundation API (where "Put Back" knows where it came from), rather than
// SDL_RemovePath, which deletes for good.
int platform_move_to_trash(const char* path)
{
    int moved = 0;

    @autoreleasepool
    {
        NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
        NSError* error = nil;
        moved = [[NSFileManager defaultManager] trashItemAtURL:url resultingItemURL:nil error:&error] ? 1 : 0;
    }

    return moved;
}
