// A few classes of Foundation as a program sees them: enough for bridge.swift and containers.swift to use and to derive
// from. Written for this test, there is no macOS SDK here.
#pragma once
#if __OBJC__
#pragma clang assume_nonnull begin
typedef signed char BOOL;  // as on Intel Macs: a _Bool here asks for the overlay of module ObjectiveC
typedef long NSInteger;
typedef unsigned long NSUInteger;

__attribute__((objc_root_class))
@interface NSObject
+ (instancetype)alloc;
- (instancetype)init;
+ (Class)class;
- (void)dealloc;
- (BOOL)isEqual:(nullable id)object;
- (NSUInteger)hash;
- (id)description;
- (id)copy;
- (id)mutableCopy;
- (NSUInteger)countByEnumeratingWithState:(void *)state objects:(void *)room count:(NSUInteger)count;
@end

@interface NSEnumerator : NSObject
- (nullable id)nextObject;
@end

@interface NSString : NSObject
+ (nullable instancetype)stringWithUTF8String:(const char *)text;
- (NSUInteger)length;
- (unsigned short)characterAtIndex:(NSUInteger)index;
- (nullable const char *)UTF8String;
- (BOOL)isEqualToString:(id)other __attribute__((swift_name("isEqual(to:)")));
- (id)stringByAppendingString:(id)other __attribute__((swift_name("appending(_:)")));
- (id)uppercaseString;
- (BOOL)hasPrefix:(id)text;
- (BOOL)hasSuffix:(id)text;
- (id)componentsSeparatedByString:(id)text __attribute__((swift_name("componentsSeparated(by:)")));
@end
@interface NSMutableString : NSString
- (void)appendString:(id)text __attribute__((swift_name("append(_:)")));
@end

@interface NSArray : NSObject
- (instancetype)initWithArray:(id)other;
- (NSUInteger)count;
- (id)objectAtIndex:(NSUInteger)index;
- (BOOL)isEqualToArray:(id)other;
- (id)componentsJoinedByString:(id)between __attribute__((swift_name("componentsJoined(by:)")));
- (nullable id)firstObject;
- (nullable id)lastObject;
- (BOOL)containsObject:(id)object __attribute__((swift_name("contains(_:)")));
- (NSUInteger)indexOfObject:(id)object __attribute__((swift_name("index(of:)")));
- (NSEnumerator *)objectEnumerator;
- (id)arrayByAddingObject:(id)object __attribute__((swift_name("adding(_:)")));
- (id)sortedArrayUsingSelector:(const void *)compare __attribute__((swift_name("sortedArray(using:)")));
@end
typedef struct {
  NSUInteger location, length;
} NSRange;
@interface NSArray (Ranges)
- (id)subarrayWithRange:(NSRange)range __attribute__((swift_name("subarray(with:)")));
@end
@interface NSMutableArray : NSArray
- (void)addObject:(id)object;
- (void)addObjectsFromArray:(id)array;
- (void)insertObject:(id)object atIndex:(NSUInteger)index;
- (void)removeObjectAtIndex:(NSUInteger)index;
- (void)removeAllObjects;
- (void)removeLastObject;
- (void)replaceObjectAtIndex:(NSUInteger)index withObject:(id)object;
- (void)sortUsingSelector:(const void *)compare __attribute__((swift_name("sort(using:)")));
@end

@interface NSDictionary : NSObject
- (instancetype)initWithDictionary:(id)other;
- (NSUInteger)count;
- (nullable id)objectForKey:(id)key;
- (NSEnumerator *)keyEnumerator;
- (id)allKeys;
- (id)allValues;
@end
@interface NSMutableDictionary : NSDictionary
- (void)setObject:(id)object forKey:(id)key;
- (void)removeObjectForKey:(id)key;
- (void)addEntriesFromDictionary:(id)other;
@end

@interface NSSet : NSObject
+ (instancetype)setWithArray:(id)array;
- (NSUInteger)count;
- (BOOL)containsObject:(id)object __attribute__((swift_name("contains(_:)")));
- (id)allObjects;
@end
@interface NSMutableSet : NSSet
- (void)addObject:(id)object;
- (void)removeObject:(id)object;
- (void)unionSet:(id)other __attribute__((swift_name("union(_:)")));
- (void)minusSet:(id)other __attribute__((swift_name("minus(_:)")));
@end

@interface NSData : NSObject
- (NSUInteger)length;
- (nullable const void *)bytes;
@end
@interface NSMutableData : NSData
- (void)appendData:(id)data __attribute__((swift_name("append(_:)")));
@end

@interface NSNumber : NSObject
+ (NSNumber *)numberWithInteger:(NSInteger)value;
- (NSInteger)integerValue;
@end

@interface NSError : NSObject
- (id)domain;
- (NSInteger)code;
- (id)localizedDescription;
@end

@protocol NSCopying
- (id)copyWithZone:(nullable void *)zone;
@end
#pragma clang assume_nonnull end
#endif
