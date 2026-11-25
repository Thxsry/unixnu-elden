// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS CoreGraphics icon renderer for EldenBoot (TB322FC Fastboot tool).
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

    // 1. Full-bleed dark slate vertical gradient background (iOS applies the squircle mask).
    CGFloat bgComps[] = {
        0.055, 0.086, 0.145, 1.0,  // #0E1625 bottom
        0.106, 0.161, 0.255, 1.0,  // #1B2941 top
    };
    CGFloat bgLocs[] = { 0.0, 1.0 };
    CGGradientRef bgGrad = CGGradientCreateWithColorComponents(cs, bgComps, bgLocs, 2);
    CGContextDrawLinearGradient(ctx, bgGrad, CGPointMake(s * 0.5, 0), CGPointMake(s * 0.5, s), 0);
    CGGradientRelease(bgGrad);

    // 2. Subtle radial ambient glow behind center emblem.
    CGFloat glowComps[] = {
        0.220, 0.741, 0.973, 0.24, // cyan glow center
        0.961, 0.420, 0.169, 0.08, // warm amber mid
        0.055, 0.086, 0.145, 0.00, // transparent edge
    };
    CGFloat glowLocs[] = { 0.0, 0.45, 1.0 };
    CGGradientRef glowGrad = CGGradientCreateWithColorComponents(cs, glowComps, glowLocs, 3);
    CGPoint center = CGPointMake(s * 0.5, s * 0.49);
    CGContextDrawRadialGradient(ctx, glowGrad, center, 0, center, s * 0.46, 0);
    CGGradientRelease(glowGrad);

    // 3. Subtle circular dark-slate badge plate with thin metallic rim.
    CGFloat plateR = s * 0.385;
    CGRect plateRect = CGRectMake(center.x - plateR, center.y - plateR, plateR * 2.0, plateR * 2.0);
    CGContextSetRGBFillColor(ctx, 0.075, 0.114, 0.192, 0.85);
    CGContextFillEllipseInRect(ctx, plateRect);
    CGContextSetRGBStrokeColor(ctx, 0.35, 0.52, 0.72, 0.28);
    CGContextSetLineWidth(ctx, s * 0.012);
    CGContextStrokeEllipseInRect(ctx, plateRect);

    // 4. Open power ring arc in crisp cyan (#38BDF8), open at the top (around +90 deg in CG coords).
    CGFloat arcR = s * 0.255;
    CGFloat strokeW = s * 0.062;
    CGFloat gapRad = 0.62; // ~35.5 deg half-gap on each side of top
    CGFloat startAngle = (CGFloat)M_PI_2 + gapRad;
    CGFloat endAngle = (CGFloat)M_PI_2 + (CGFloat)(2.0 * M_PI) - gapRad;

    CGContextSaveGState(ctx);
    CGContextSetLineWidth(ctx, strokeW);
    CGContextSetLineCap(ctx, kCGLineCapRound);
    CGContextSetRGBStrokeColor(ctx, 0.220, 0.741, 0.973, 1.0);
    CGContextAddArc(ctx, center.x, center.y, arcR, startAngle, endAngle, 0);
    CGContextStrokePath(ctx);
    CGContextRestoreGState(ctx);

    // 5. Vibrant orange-amber lightning bolt rising through the top opening of the power ring.
    // CoreGraphics y-axis increases upward.
    CGMutablePathRef bolt = CGPathCreateMutable();
    CGPathMoveToPoint(bolt, NULL, s * 0.535, s * 0.805);
    CGPathAddLineToPoint(bolt, NULL, s * 0.385, s * 0.525);
    CGPathAddLineToPoint(bolt, NULL, s * 0.495, s * 0.525);
    CGPathAddLineToPoint(bolt, NULL, s * 0.445, s * 0.305);
    CGPathAddLineToPoint(bolt, NULL, s * 0.625, s * 0.575);
    CGPathAddLineToPoint(bolt, NULL, s * 0.515, s * 0.575);
    CGPathCloseSubpath(bolt);

    CGContextSaveGState(ctx);
    CGContextSetShadowWithColor(ctx, CGSizeMake(0, 0), s * 0.045,
                                CGColorCreateGenericRGB(1.0, 0.45, 0.12, 0.55));
    CGContextAddPath(ctx, bolt);
    CGContextClip(ctx);

    CGFloat boltComps[] = {
        0.933, 0.322, 0.063, 1.0, // #EE5210 deep orange
        1.000, 0.647, 0.141, 1.0, // #FFA524 bright amber
    };
    CGFloat boltLocs[] = { 0.0, 1.0 };
    CGGradientRef boltGrad = CGGradientCreateWithColorComponents(cs, boltComps, boltLocs, 2);
    CGContextDrawLinearGradient(ctx, boltGrad, CGPointMake(s * 0.5, s * 0.30), CGPointMake(s * 0.5, s * 0.81), 0);
    CGGradientRelease(boltGrad);
    CGContextRestoreGState(ctx);

    // Crisp light edge highlight on the lightning bolt.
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
            { "AppIcon60x60@2x.png",        120 },
            { "AppIcon76x76@2x~ipad.png",   152 },
            { "AppIcon83.5x83.5@2x~ipad.png", 167 },
            { "AppIcon60x60@3x.png",        180 },
            { "AppIcon1024x1024.png",      1024 },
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
