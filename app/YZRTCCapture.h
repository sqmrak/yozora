#import <Foundation/Foundation.h>

@interface YZRTCCapture : NSObject
@property (nonatomic, readonly) unsigned requestID;
- (id)initWithRequest:(unsigned)requestID camera:(BOOL)camera;
- (void)stop;
@end
