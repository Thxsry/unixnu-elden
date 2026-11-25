// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS CoreGraphics icon renderer for EldenBootV2 (TB322FC Hardware Control & Diagnostics).
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#include <math.h>
#include <stdio.h>

static BOOL writeIconPng(NSString *path, int px) {
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!cs) return NO;
    CGContextRef ctx = CGBitmapContextCreate(NULL, (size_t)px, (size_t)px, 8, (size_t)px * 4, cs,
                                             kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    if (!ctx) {
        CGColorSpaceRelease(cs);
        return NO;
    }

    CGFloat s = (CGFloat)px;
    CGContextSetAllowsAntialiasing(ctx, true);
    CGContextSetShouldAntialias(ctx, true);

    // 1. Deep indigo-slate gradient background.
    CGFloat bgComps[] = {
        0.043, 0.071, 0.133, 1.0,  // #0B1222 bottom
        0.098, 0.149, 0.267, 1.0,  // #192644 top
    };
    CGFloat bgLocs[] = { 0.0, 1.0 };
    CGGradientRef bgGrad = CGGradientCreateWithColorComponents(cs, bgComps, bgLocs, 2);
    CGContextDrawLinearGradient(ctx, bgGrad, CGPointMake(s * 0.5, 0), CGPointMake(s * 0.5, s), 0);
    CGGradientRelease(bgGrad);

    // 2. Radial diagnostic glow.
    CGFloat glowComps[] = {
        0.180, 0.800, 0.960, 0.28,
        0.960, 0.420, 0.160, 0.10,
        0.043, 0.071, 0.133, 0.00,
    };
    CGFloat glowLocs[] = { 0.0, 0.48, 1.0 };
    CGGradientRef glowGrad = CGGradientCreateWithColorComponents(cs, glowComps, glowLocs, 3);
    CGPoint center = CGPointMake(s * 0.5, s * 0.5);
    CGContextDrawRadialGradient(ctx, glowGrad, center, 0, center, s * 0.48, 0);
    CGGradientRelease(glowGrad);

    // 3. Outer subtle hardware diagnostic ring.
    CGFloat outerR = s * 0.405;
    CGRect outerRect = CGRectMake(center.x - outerR, center.y - outerR, outerR * 2.0, outerR * 2.0);
    CGContextSetRGBFillColor(ctx, 0.067, 0.106, 0.188, 0.86);
    CGContextFillEllipseInRect(ctx, outerRect);
    CGContextSetRGBStrokeColor(ctx, 0.35, 0.62, 0.86, 0.34);
    CGContextSetLineWidth(ctx, s * 0.012);
    CGContextStrokeEllipseInRect(ctx, outerRect);

    // 4. Dual-X stereo haptic arc ticks on left & right of the power ring.
    CGContextSaveGState(ctx);
    CGContextSetLineWidth(ctx, s * 0.028);
    CGContextSetLineCap(ctx, kCGLineCapRound);
    CGContextSetRGBStrokeColor(ctx, 0.251, 0.863, 0.690, 0.85); // emerald-teal
    CGFloat waveR = s * 0.335;
    CGContextAddArc(ctx, center.x, center.y, waveR, (CGFloat)M_PI - 0.38, (CGFloat)M_PI + 0.38, 0);
    CGContextStrokePath(ctx);
    CGContextAddArc(ctx, center.x, center.y, waveR, -0.38, 0.38, 0);
    CGContextStrokePath(ctx);
    CGContextRestoreGState(ctx);

    // 5. Open power ring arc in crisp cyan.
    CGFloat arcR = s * 0.240;
    CGFloat strokeW = s * 0.058;
    CGFloat gapRad = 0.62;
    CGFloat startAngle = (CGFloat)M_PI_2 + gapRad;
    CGFloat endAngle = (CGFloat)M_PI_2 + (CGFloat)(2.0 * M_PI) - gapRad;

    CGContextSaveGState(ctx);
    CGContextSetLineWidth(ctx, strokeW);
    CGContextSetLineCap(ctx, kCGLineCapRound);
    CGContextSetRGBStrokeColor(ctx, 0.220, 0.741, 0.973, 1.0);
    CGContextAddArc(ctx, center.x, center.y, arcR, startAngle, endAngle, 0);
    CGContextStrokePath(ctx);
    CGContextRestoreGState(ctx);

    // 6. Vibrant orange-amber lightning bolt.
    CGMutablePathRef bolt = CGPathCreateMutable();
    CGPathMoveToPoint(bolt, NULL, s * 0.535, s * 0.805);
    CGPathAddLineToPoint(bolt, NULL, s * 0.390, s * 0.525);
    CGPathAddLineToPoint(bolt, NULL, s * 0.495, s * 0.525);
    CGPathAddLineToPoint(bolt, NULL, s * 0.448, s * 0.310);
    CGPathAddLineToPoint(bolt, NULL, s * 0.620, s * 0.575);
    CGPathAddLineToPoint(bolt, NULL, s * 0.515, s * 0.575);
    CGPathCloseSubpath(bolt);

    CGContextSaveGState(ctx);
    CGColorRef shadowCol = CGColorCreateGenericRGB(1.0, 0.45, 0.12, 0.55);
    CGContextSetShadowWithColor(ctx, CGSizeMake(0, 0), s * 0.045, shadowCol);
    CGColorRelease(shadowCol);
    CGContextAddPath(ctx, bolt);
    CGContextClip(ctx);

    CGFloat boltComps[] = {
        0.933, 0.322, 0.063, 1.0,
        1.000, 0.647, 0.141, 1.0,
    };
    CGFloat boltLocs[] = { 0.0, 1.0 };
    CGGradientRef boltGrad = CGGradientCreateWithColorComponents(cs, boltComps, boltLocs, 2);
    CGContextDrawLinearGradient(ctx, boltGrad, CGPointMake(s * 0.5, s * 0.30), CGPointMake(s * 0.5, s * 0.81), 0);
    CGGradientRelease(boltGrad);
    CGContextRestoreGState(ctx);

    CGContextSaveGState(ctx);
    CGContextAddPath(ctx, bolt);
    CGContextSetRGBStrokeColor(ctx, 1.0, 0.88, 0.65, 0.55);
    CGContextSetLineWidth(ctx, s * 0.008);
    CGContextSetLineJoin(ctx, kCGLineJoinRound);
    CGContextStrokePath(ctx);
    CGContextRestoreGState(ctx);
    CGPathRelease(bolt);

    CGImageRef image = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    CGColorSpaceRelease(cs);
    if (!image) return NO;

    NSURL *url = [NSURL fileURLWithPath:path];
    CGImageDestinationRef dst = CGImageDestinationCreateWithURL((__bridge CFURLRef)url, CFSTR("public.png"), 1, NULL);
    if (!dst) {
        CGImageRelease(image);
        return NO;
    }
    CGImageDestinationAddImage(dst, image, NULL);
    BOOL ok = CGImageDestinationFinalize(dst);
    CFRelease(dst);
    CGImageRelease(image);
    return ok;
}

int main(int argc, char *argv[]) {
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "Usage: %s <output-dir>\n", argv[0]);
            return 1;
        }
        NSString *dir = @(argv[1]);
        struct { const char *name; int px; } specs[] = {
            { "AppIcon60x60@2x.png",         120 },
            { "AppIcon76x76@2x~ipad.png",    152 },
            { "AppIcon83.5x83.5@2x~ipad.png",167 },
            { "AppIcon60x60@3x.png",         180 },
            { "AppIcon1024x1024.png",       1024 },
        };
        for (size_t i = 0; i < sizeof(specs) / sizeof(specs[0]); ++i) {
            NSString *out = [dir stringByAppendingPathComponent:@(specs[i].name)];
            if (!writeIconPng(out, specs[i].px)) {
                fprintf(stderr, "Failed to generate %s\n", out.UTF8String);
                return 2;
            }
        }
    }
    return 0;
}
