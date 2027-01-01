#pragma once

#include "emboss/types.hpp"

#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <functional>
#include <string>

// ScreenCaptureKit output adapter. Frames are converted to canonical tightly
// packed RGBA8 and handed to the core; one serial capture queue per stream.
@interface EmbossCapture : NSObject <SCStreamOutput, SCStreamDelegate>
- (instancetype)initWithFrameCallback:(std::function<void(emboss::Frame&&)>)frameCallback
                        errorCallback:(std::function<void(std::string)>)errorCallback;
- (BOOL)startWithFilter:(SCContentFilter*)filter
             sourceRect:(CGRect)sourceRect
                  width:(int)width
                 height:(int)height
                    fps:(int)fps
                  error:(NSString**)errorOut;
- (BOOL)updateWithSourceRect:(CGRect)sourceRect
                       width:(int)width
                      height:(int)height
                         fps:(int)fps
                       error:(NSString**)errorOut;
- (void)stop;
@end
