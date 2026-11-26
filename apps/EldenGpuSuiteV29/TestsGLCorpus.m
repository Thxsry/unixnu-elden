// GL IR translator coverage with real GLSL (bili black video, Root-423).
// - gles/sampler-arg-phi-fbo: the smallest program whose GL IR carries a phi of two edges: a user function taking a sampler2D, called
//   with two samplers (Apple's front end passes the unit as an int, switches on it and merges the texture and sampler arguments with
//   add_incoming count 2). Our translator refused that ("add_incoming with a count other than 1") and the GLVM fallback drew nothing.
// - gles/bili-video-blur-fbo: the owner's video app's own NV12 program (corpus/bili/fs-01959d63d-*, the 6114-byte GL IR of Root-423
//   gir#2) with its vertex program, fed a flat grey frame; the blurred and the plain path must both give grey 168.
// - gles/glsl-corpus-bili: every GLSL ES program of that app (corpus/bili, text extracted from its binary): compiled, linked and drawn
//   once (a synthesized partner shader on the other stage), with what our GL IR translator made of it: accepted, refused and drawn
//   through Apple's GLVM bitcode (with the refusal), or refused outright. One "glsl-corpus" record per program; the GL IR blobs go out as
//   the hook's "glir" records labelled with the file name, for an offline replay.
#define GLES_SILENCE_DEPRECATION 1
#import "Suite.h"
#import <OpenGLES/EAGL.h>
#import <OpenGLES/ES3/gl.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>

extern NSString *gGLIRLabel;
extern void GLMissingHook(void);
extern void GLPipelineHook(void);
extern NSUInteger GLNotesMark(void);
extern NSString *GLNotesSince(NSUInteger start);

static GLuint CShader(GLenum type, NSString *src, NSString **err) {
    const char *c = src.UTF8String;
    GLuint s = glCreateShader(type); glShaderSource(s, 1, &c, NULL); glCompileShader(s);
    GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[400] = {0}; glGetShaderInfoLog(s, sizeof log - 1, NULL, log);
        if (err) *err = [NSString stringWithFormat:@"%s compile: %s", type == GL_VERTEX_SHADER ? "vs" : "fs", log];
        glDeleteShader(s); return 0;
    }
    return s;
}
static GLuint CProgram(NSString *vs, NSString *fs, NSString **err, BOOL *compiled) {
    GLuint v = CShader(GL_VERTEX_SHADER, vs, err), f = v ? CShader(GL_FRAGMENT_SHADER, fs, err) : 0;
    if (compiled) *compiled = v && f;
    if (!v || !f) { if (v) glDeleteShader(v); return 0; }
    GLuint p = glCreateProgram(); glAttachShader(p, v); glAttachShader(p, f);
    glBindAttribLocation(p, 0, "elden_pos");
    glLinkProgram(p); glDeleteShader(v); glDeleteShader(f);
    GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[400] = {0}; glGetProgramInfoLog(p, sizeof log - 1, NULL, log);
        if (err) *err = [NSString stringWithFormat:@"link: %s", log];
        glDeleteProgram(p); return 0;
    }
    return p;
}
// What the hook noted for the GL IR functions made since `mark`: "glir" (our translator), "glvm" (refused, drawn from Apple's GLVM
// AIR; with the refusal), "apple" (refused outright: Apple's own function object, which no pipeline of this device can use), or "-".
static NSString *GLIROutcome(NSUInteger mark, NSString **why) {
    NSString *notes = GLNotesSince(mark) ?: @"";
    NSString *outcome = @"-";
    for (NSString *line in [notes componentsSeparatedByString:@"\n"]) {
        NSRange r = [line rangeOfString:@"GLIR type "];
        if (r.location == NSNotFound) continue;
        NSString *o = [line containsString:@"GLVM AIR"] ? @"glvm" : [line containsString:@"-> NBFunction"] ? @"glir" : @"apple";
        if ([o isEqualToString:@"glvm"] || [o isEqualToString:@"apple"] || [outcome isEqualToString:@"-"]) outcome = o;
        NSRange w = [line rangeOfString:@" why "];
        if (w.location != NSNotFound && why) *why = [line substringFromIndex:NSMaxRange(w)];
        if ([o isEqualToString:@"apple"]) break;
    }
    return outcome;
}
static GLuint Tex1(const uint8_t rgba[4]) {
    GLuint t; glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t);
    uint8_t px[16]; for (int i = 0; i < 4; i++) memcpy(px + 4 * i, rgba, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}
typedef struct { GLuint fbo, rb; } CTarget;
static CTarget CTargetMake(int w, int h) {
    CTarget t; glGenFramebuffers(1, &t.fbo); glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
    glGenRenderbuffers(1, &t.rb); glBindRenderbuffer(GL_RENDERBUFFER, t.rb); glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, t.rb);
    glViewport(0, 0, w, h);
    return t;
}
static void CTargetFree(CTarget t) { glDeleteRenderbuffers(1, &t.rb); glDeleteFramebuffers(1, &t.fbo); }
static void CQuad(GLint loc) {
    static const GLfloat q[] = {-1, -1, 1, -1, -1, 1, 1, 1};
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    if (loc >= 0) { glEnableVertexAttribArray((GLuint)loc); glVertexAttribPointer((GLuint)loc, 2, GL_FLOAT, GL_FALSE, 0, q); }
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    if (loc >= 0) glDisableVertexAttribArray((GLuint)loc);
}

// ---- the smallest two-edge phi ------------------------------------------------------------------------------------------------------
static GSResult *SamplerArgPhi(void) {
    EAGLContext *ctx = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES2];
    if (!ctx) return [GSResult fail:@"no ES2 context"];
    [EAGLContext setCurrentContext:ctx];
    CTarget t = CTargetMake(32, 32);
    NSString *err = nil;
    const NSUInteger mark = GLNotesMark();
    GLuint p = CProgram(@"attribute vec2 elden_pos; varying vec2 uv; void main(){ uv = elden_pos * 0.5 + 0.5; gl_Position = vec4(elden_pos, 0.0, 1.0); }",
                        @"precision mediump float; varying vec2 uv; uniform sampler2D tA; uniform sampler2D tB;\n"
                        @"vec4 pick(sampler2D s, vec2 c) { return texture2D(s, c); }\n"
                        @"void main(){ gl_FragColor = pick(tA, uv) * 0.5 + pick(tB, uv) * 0.5; }", &err, NULL);
    NSString *got = nil, *outcome = @"-", *why = nil; BOOL good = NO;
    if (p) {
        static const uint8_t red[4] = {255, 0, 0, 255}, green[4] = {0, 255, 0, 255};
        glActiveTexture(GL_TEXTURE0); GLuint a = Tex1(red);
        glActiveTexture(GL_TEXTURE1); GLuint b = Tex1(green);
        glUseProgram(p);
        glUniform1i(glGetUniformLocation(p, "tA"), 0); glUniform1i(glGetUniformLocation(p, "tB"), 1);
        glClearColor(0, 0, 1, 1); glClear(GL_COLOR_BUFFER_BIT);
        gGLIRLabel = @"sampler-arg-phi";
        CQuad(0);
        uint8_t px[4] = {0}; glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        gGLIRLabel = nil;
        outcome = GLIROutcome(mark, &why);
        got = [NSString stringWithFormat:@"centre %u,%u,%u,%u, GL IR %@%@", px[0], px[1], px[2], px[3], outcome, why ? [@" (" stringByAppendingFormat:@"%@)", why] : @""];
        good = abs(px[0] - 128) <= 3 && abs(px[1] - 128) <= 3 && px[2] <= 3 && px[3] == 255 && [outcome isEqualToString:@"glir"];
        glDeleteTextures(1, &a); glDeleteTextures(1, &b); glDeleteProgram(p);
    } else got = err;
    CTargetFree(t); [EAGLContext setCurrentContext:nil];
    return good ? [GSResult pass:got] : [GSResult fail:[got stringByAppendingString:@" (want 128,128,0,255 through our GL IR translator)"]];
}

// ---- the video app's own NV12 program --------------------------------------------------------------------------------------------
static NSString *CorpusDir(void) { return [NSBundle.mainBundle.resourcePath stringByAppendingPathComponent:@"glsl-corpus-bili"]; }
static NSString *CorpusFile(NSString *prefix) {
    for (NSString *f in [[NSFileManager.defaultManager contentsOfDirectoryAtPath:CorpusDir() error:nil] sortedArrayUsingSelector:@selector(compare:)])
        if ([f hasPrefix:prefix]) return [NSString stringWithContentsOfFile:[CorpusDir() stringByAppendingPathComponent:f] encoding:NSUTF8StringEncoding error:nil];
    return nil;
}
static GSResult *BiliVideoBlur(void) {
    NSString *fs = CorpusFile(@"fs-01959d63d-"), *vs = CorpusFile(@"vs-01959c6");
    if (!fs || !vs) return [GSResult fail:@"corpus/bili program missing from the bundle"];
    EAGLContext *ctx = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES2];
    if (!ctx) return [GSResult fail:@"no ES2 context"];
    [EAGLContext setCurrentContext:ctx];
    const int W = 64, H = 36;
    CTarget t = CTargetMake(W, H);
    NSString *err = nil;
    const NSUInteger mark = GLNotesMark();
    // The app's vertex program names its attributes aPosition and aTextureCoord.
    const char *c1 = vs.UTF8String, *c2 = fs.UTF8String;
    GLuint v = glCreateShader(GL_VERTEX_SHADER); glShaderSource(v, 1, &c1, NULL); glCompileShader(v);
    GLuint f = glCreateShader(GL_FRAGMENT_SHADER); glShaderSource(f, 1, &c2, NULL); glCompileShader(f);
    GLint okv = 0, okf = 0; glGetShaderiv(v, GL_COMPILE_STATUS, &okv); glGetShaderiv(f, GL_COMPILE_STATUS, &okf);
    GLuint p = 0;
    if (okv && okf) {
        p = glCreateProgram(); glAttachShader(p, v); glAttachShader(p, f);
        glBindAttribLocation(p, 0, "aPosition"); glBindAttribLocation(p, 1, "aTextureCoord"); glLinkProgram(p);
        GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
        if (!ok) { glDeleteProgram(p); p = 0; err = @"link failed"; }
    } else err = [NSString stringWithFormat:@"compile vs %d fs %d", okv, okf];
    glDeleteShader(v); glDeleteShader(f);
    NSMutableArray *parts = [NSMutableArray array]; BOOL good = p != 0;
    NSString *outcome = @"-", *why = nil;
    if (p) {
        // Y 0xa0 and CbCr 0x80 0x80 (neutral): BT.601 video range gives (160 - 16) * 1.164 = 167.6 grey, blurred or not.
        GLuint ty, tuv; uint8_t y[16 * 16], uv[8 * 8 * 2];
        memset(y, 0xa0, sizeof y); memset(uv, 0x80, sizeof uv);
        glActiveTexture(GL_TEXTURE0); glGenTextures(1, &ty); glBindTexture(GL_TEXTURE_2D, ty);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, 16, 16, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, y);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glActiveTexture(GL_TEXTURE1); glGenTextures(1, &tuv); glBindTexture(GL_TEXTURE_2D, tuv);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE_ALPHA, 8, 8, 0, GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, uv);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glUseProgram(p);
        glUniform1i(glGetUniformLocation(p, "uSampler"), 0); glUniform1i(glGetUniformLocation(p, "uSampler1"), 1);
        static const GLfloat conv[9] = {1.164f, 1.164f, 1.164f, 0.0f, -0.392f, 2.017f, 1.596f, -0.813f, 0.0f};
        static const GLfloat ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        glUniformMatrix3fv(glGetUniformLocation(p, "uConvert"), 1, GL_FALSE, conv);
        glUniformMatrix4fv(glGetUniformLocation(p, "daltonizerMatrix"), 1, GL_FALSE, ident);
        glUniform1i(glGetUniformLocation(p, "enableDaltonism"), 0);
        glUniform2f(glGetUniformLocation(p, "uTexelSize"), 16, 16); glUniform2f(glGetUniformLocation(p, "uTexelOffset"), 1, 1);
        static const GLfloat pos[] = {-1, -1, 0, 1, 1, -1, 0, 1, -1, 1, 0, 1, 1, 1, 0, 1};
        static const GLfloat tc[] = {0, 0, 0, 1, 1, 0, 0, 1, 0, 1, 0, 1, 1, 1, 0, 1};
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glEnableVertexAttribArray(0); glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, pos);
        glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 0, tc);
        // displayRect inside the frame: the blurred path; outside: the plain path. The app draws its video quad as a triangle fan.
        const GLfloat rects[2][4] = {{0, 0, 1, 1}, {2, 2, 3, 3}};
        static const GLfloat fpos[] = {-1, -1, 0, 1, 1, -1, 0, 1, 1, 1, 0, 1, -1, 1, 0, 1};
        static const GLfloat ftc[] = {0, 0, 0, 1, 1, 0, 0, 1, 1, 1, 0, 1, 0, 1, 0, 1};
        for (int k = 0; k < 2; k++) {
            glUniform4fv(glGetUniformLocation(p, "displayRect"), 1, rects[k]);
            glClearColor(0, 0, 0, 0); glClear(GL_COLOR_BUFFER_BIT);
            glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, fpos); glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 0, ftc);
            if (k == 0) gGLIRLabel = @"bili-video-blur";
            glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
            uint8_t px[4] = {0}; glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            gGLIRLabel = nil;
            const BOOL ok = abs(px[0] - 168) <= 5 && abs(px[1] - 168) <= 5 && abs(px[2] - 168) <= 5 && px[3] == 255;
            [parts addObject:[NSString stringWithFormat:@"%s %u,%u,%u,%u%s", k ? "plain" : "blurred", px[0], px[1], px[2], px[3], ok ? "" : " (want 168 grey)"]];
            good = good && ok;
        }
        // Center-dark 4x4 patch (Y=0x20 -> ~19 grey) inside bright surround (Y=0xe0 -> ~242 grey): plain path must stay dark (~19),
        // while 15x15 Gaussian blur path mixes surround into centre (~220), proving the blur loop actually executes.
        for (int row = 0; row < 16; row++)
            for (int col = 0; col < 16; col++)
                y[row * 16 + col] = (row >= 6 && row <= 9 && col >= 6 && col <= 9) ? 0x20 : 0xe0;
        glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, ty);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 16, 16, GL_LUMINANCE, GL_UNSIGNED_BYTE, y);
        uint8_t patBlur[4] = {0}, patPlain[4] = {0};
        for (int k = 0; k < 2; k++) {
            glUniform4fv(glGetUniformLocation(p, "displayRect"), 1, rects[k]);
            glClearColor(0, 0, 0, 0); glClear(GL_COLOR_BUFFER_BIT);
            glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, fpos); glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 0, ftc);
            glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
            glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, k ? patPlain : patBlur);
        }
        const BOOL patOk = patPlain[0] <= 35 && patBlur[0] >= 180 && (int)patBlur[0] - (int)patPlain[0] >= 150 &&
                           abs((int)patBlur[0] - (int)patBlur[1]) <= 4 && abs((int)patBlur[1] - (int)patBlur[2]) <= 4 &&
                           patBlur[3] == 255 && patPlain[3] == 255;
        [parts addObject:[NSString stringWithFormat:@"patch-blur %u vs plain %u%s", patBlur[0], patPlain[0], patOk ? "" : " (want blur>=180 plain<=35)"]];
        good = good && patOk;
        (void)pos; (void)tc;
        outcome = GLIROutcome(mark, &why);
        good = good && [outcome isEqualToString:@"glir"];
        glDisableVertexAttribArray(0); glDisableVertexAttribArray(1);
        glDeleteTextures(1, &ty); glDeleteTextures(1, &tuv); glDeleteProgram(p);
    }
    CTargetFree(t); [EAGLContext setCurrentContext:nil];
    NSString *msg = p || !err ? [NSString stringWithFormat:@"%@; GL IR %@%@", [parts componentsJoinedByString:@", "], outcome,
                                 why ? [NSString stringWithFormat:@" (%@)", why] : @""] : err;
    return good ? [GSResult pass:msg] : [GSResult fail:msg];
}

// ---- every program of the app ---------------------------------------------------------------------------------------------------
// The partner of a corpus fragment program: a vertex program writing every varying the fragment program reads (a constant), from one
// attribute elden_pos. The partner of a corpus vertex program: a fragment program of one constant colour.
static NSString *PartnerVS(NSString *fs, BOOL es3) {
    // Strip /*...*/ and //... comments so commented-out declarations do not confuse parsing.
    NSString *clean = [[NSRegularExpression regularExpressionWithPattern:@"/\\*[\\s\\S]*?\\*/|//[^\\n]*" options:0 error:nil]
                        stringByReplacingMatchesInString:fs options:0 range:NSMakeRange(0, fs.length) withTemplate:@" "];
    // Collect integer constants (#define NAME N and const [prec] int/uint NAME = N;) for array varying dimensions.
    NSMutableDictionary<NSString *, NSString *> *consts = [NSMutableDictionary dictionary];
    for (NSString *cp in @[ @"\\bconst\\s+(?:(?:lowp|mediump|highp)\\s+)?(?:int|uint)\\s+(\\w+)\\s*=\\s*(\\d+)\\s*;",
                            @"(?m)^\\s*#define\\s+(\\w+)\\s+(\\d+)\\b" ]) {
        NSRegularExpression *cre = [NSRegularExpression regularExpressionWithPattern:cp options:0 error:nil];
        for (NSTextCheckingResult *m in [cre matchesInString:clean options:0 range:NSMakeRange(0, clean.length)])
            consts[[clean substringWithRange:[m rangeAtIndex:1]]] = [clean substringWithRange:[m rangeAtIndex:2]];
    }
    // Keep only top-level declarations outside {...} and (...) so function parameters (`in float x`) are ignored.
    NSMutableString *top = [NSMutableString stringWithCapacity:clean.length];
    int depthB = 0, depthP = 0;
    for (NSUInteger i = 0; i < clean.length; i++) {
        unichar c = [clean characterAtIndex:i];
        if (c == '{') depthB++;
        else if (c == '}') { if (depthB > 0) depthB--; [top appendString:@";"]; }
        else if (c == '(') depthP++;
        else if (c == ')') { if (depthP > 0) depthP--; }
        else if (depthB == 0 && depthP == 0) [top appendFormat:@"%C", c];
    }
    NSMutableString *decl = [NSMutableString string], *body = [NSMutableString string];
    NSMutableSet<NSString *> *seen = [NSMutableSet set];
    NSString *types = @"float|vec[234]|ivec[234]|uvec[234]|int|uint|mat[234](?:x[234])?";
    NSString *pattern = es3
        ? [NSString stringWithFormat:@"(?:^|[;\\n])\\s*((?:(?:flat|smooth|centroid|noperspective)\\s+)*)in\\s+(?:(lowp|mediump|highp)\\s+)?(%@)\\s+([^;]+);", types]
        : [NSString stringWithFormat:@"\\bvarying\\s+(?:(lowp|mediump|highp)\\s+)?(%@)\\s+([^;]+);", types];
    NSRegularExpression *re = [NSRegularExpression regularExpressionWithPattern:pattern options:0 error:nil];
    NSRegularExpression *itemRe = [NSRegularExpression regularExpressionWithPattern:@"^(\\w+)(?:\\s*\\[\\s*(\\w+)\\s*\\])?$" options:0 error:nil];
    for (NSTextCheckingResult *m in [re matchesInString:top options:0 range:NSMakeRange(0, top.length)]) {
        NSString *(^grp)(NSUInteger) = ^NSString *(NSUInteger i) { NSRange r = [m rangeAtIndex:i]; return r.location == NSNotFound ? nil : [top substringWithRange:r]; };
        NSUInteger o = es3 ? 1 : 0;
        NSString *qual = es3 ? grp(1) : nil, *prec = grp(1 + o), *type = grp(2 + o), *list = grp(3 + o);
        if (es3 && (!qual || qual.length == 0) && ([type hasPrefix:@"i"] || [type hasPrefix:@"u"])) qual = @"flat ";
        for (NSString *rawPart in [list componentsSeparatedByString:@","]) {
            NSString *part = [rawPart stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
            NSTextCheckingResult *dm = [itemRe firstMatchInString:part options:0 range:NSMakeRange(0, part.length)];
            if (!dm) continue;
            NSString *name = [part substringWithRange:[dm rangeAtIndex:1]];
            if ([seen containsObject:name]) continue;
            [seen addObject:name];
            NSRange cr = [dm rangeAtIndex:2];
            NSString *count = cr.location == NSNotFound ? nil : [part substringWithRange:cr];
            if (count && !isdigit([count characterAtIndex:0])) count = consts[count];
            [decl appendFormat:@"%@%@ %@%@ %@%@;\n", qual ?: @"", es3 ? @"out" : @"varying", prec ? [prec stringByAppendingString:@" "] : @"", type, name,
                               count ? [NSString stringWithFormat:@"[%@]", count] : @""];
            NSString *value = [type hasPrefix:@"i"] || [type hasPrefix:@"u"] ? [NSString stringWithFormat:@"%@(1)", type] : [NSString stringWithFormat:@"%@(0.5)", type];
            if (count) for (int i = 0; i < count.intValue; i++) [body appendFormat:@"  %@[%d] = %@;\n", name, i, value];
            else [body appendFormat:@"  %@ = %@;\n", name, value];
        }
    }
    return es3 ? [NSString stringWithFormat:@"#version 300 es\nin vec2 elden_pos;\n%@void main() {\n%@  gl_Position = vec4(elden_pos, 0.0, 1.0);\n}\n", decl, body]
               : [NSString stringWithFormat:@"attribute vec2 elden_pos;\n%@void main() {\n%@  gl_Position = vec4(elden_pos, 0.0, 1.0);\n}\n", decl, body];
}
// A fragment program without a default float precision gets one, after any leading preprocessor lines (#version, #extension).
static NSString *WithPrecision(NSString *fs) {
    if ([fs rangeOfString:@"precision\\s+(lowp|mediump|highp)\\s+float" options:NSRegularExpressionSearch].location != NSNotFound) return fs;
    NSMutableArray *lines = [[fs componentsSeparatedByString:@"\n"] mutableCopy];
    NSUInteger at = 0;
    for (NSUInteger i = 0; i < lines.count; i++) {
        NSString *t = [lines[i] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        if ([t hasPrefix:@"#version"] || [t hasPrefix:@"#extension"]) at = i + 1;
    }
    [lines insertObject:@"precision mediump float;" atIndex:at];
    return [lines componentsJoinedByString:@"\n"];
}
static GSResult *Corpus(void) {
    NSArray *files = [[[NSFileManager.defaultManager contentsOfDirectoryAtPath:CorpusDir() error:nil]
                        filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"SELF ENDSWITH '.glsl'"]] sortedArrayUsingSelector:@selector(compare:)];
    if (!files.count) return [GSResult fail:@"corpus/bili missing from the bundle"];
    EAGLContext *c2 = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES2];
    EAGLContext *c3 = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES3];
    if (!c2 || !c3) return [GSResult fail:@"no ES2/ES3 context"];
    NSUInteger n = 0, compiled = 0, linked = 0, glir = 0, glvm = 0, apple = 0, none = 0, templates = 0;
    NSMutableArray *gaps = [NSMutableArray array], *failures = [NSMutableArray array];
    NSMutableDictionary *reasons = [NSMutableDictionary dictionary];
    static const uint8_t grey[4] = {128, 128, 128, 255};
    for (NSString *file in files) {
        @autoreleasepool {
            NSString *src = [NSString stringWithContentsOfFile:[CorpusDir() stringByAppendingPathComponent:file] encoding:NSUTF8StringEncoding error:nil];
            if (!src) continue;
            n++;
            const BOOL fsKind = [file hasPrefix:@"fs-"], es3 = [src containsString:@"#version 300 es"];
            const BOOL templ = [src rangeOfString:@"%[0-9.]*[dsf@]" options:NSRegularExpressionSearch].location != NSNotFound;
            templates += templ;
            [EAGLContext setCurrentContext:es3 ? c3 : c2];
            CTarget t = CTargetMake(16, 16);
            GLuint texs[8];
            for (int u = 0; u < 8; u++) { glActiveTexture(GL_TEXTURE0 + u); texs[u] = Tex1(grey); }
            NSString *vs = fsKind ? PartnerVS(src, es3) : src;
            NSString *fs = fsKind ? WithPrecision(src)
                                  : (es3 ? @"#version 300 es\nprecision mediump float; out vec4 elden_o; void main(){ elden_o = vec4(0.5); }"
                                         : @"precision mediump float; void main(){ gl_FragColor = vec4(0.5); }");
            NSString *err = nil; BOOL comp = NO;
            const NSUInteger mark = GLNotesMark();
            GLuint p = CProgram(vs, fs, &err, &comp);
            compiled += comp;
            NSString *outcome = @"-", *why = nil, *pixel = @"-";
            if (p) {
                linked++;
                glUseProgram(p);
                GLint count = 0; glGetProgramiv(p, GL_ACTIVE_UNIFORMS, &count);
                int unit = 0;
                for (GLint i = 0; i < count; i++) {
                    char name[128]; GLint size = 0; GLenum type = 0; glGetActiveUniform(p, (GLuint)i, sizeof name, NULL, &size, &type, name);
                    GLint loc = glGetUniformLocation(p, name);
                    if (loc < 0) continue;
                    // Initialize scalar/vector uniforms to small positive non-zero values (0.25 / 1) so shaders using
                    // uniform loop steps (e.g. step += stepInput, x += pixelWidth) terminate quickly instead of hanging the GPU.
                    if (type == GL_SAMPLER_2D) glUniform1i(loc, unit++ % 8);
                    else if (type == GL_FLOAT) glUniform1f(loc, 0.25f);
                    else if (type == GL_FLOAT_VEC2) glUniform2f(loc, 0.25f, 0.25f);
                    else if (type == GL_FLOAT_VEC3) glUniform3f(loc, 0.25f, 0.25f, 0.25f);
                    else if (type == GL_FLOAT_VEC4) glUniform4f(loc, 0.25f, 0.25f, 0.25f, 1.0f);
                    else if (type == GL_INT || type == GL_BOOL) glUniform1i(loc, 1);
                    else if (type == GL_INT_VEC2 || type == GL_BOOL_VEC2) glUniform2i(loc, 1, 1);
                    else if (type == GL_INT_VEC3 || type == GL_BOOL_VEC3) glUniform3i(loc, 1, 1, 1);
                    else if (type == GL_INT_VEC4 || type == GL_BOOL_VEC4) glUniform4i(loc, 1, 1, 1, 1);
                }
                GLint attrs = 0; glGetProgramiv(p, GL_ACTIVE_ATTRIBUTES, &attrs);
                for (GLint i = 0; i < attrs; i++) {
                    char name[128]; GLint size = 0; GLenum type = 0; glGetActiveAttrib(p, (GLuint)i, sizeof name, NULL, &size, &type, name);
                    GLint loc = glGetAttribLocation(p, name);
                    if (loc > 0) glVertexAttrib4f((GLuint)loc, 0.5f, 0.5f, 0.5f, 1.0f);
                }
                glClearColor(0, 0, 0, 0); glClear(GL_COLOR_BUFFER_BIT);
                gGLIRLabel = file;
                CQuad(fsKind ? 0 : (attrs ? glGetAttribLocation(p, "aPosition") : -1));
                uint8_t px[4] = {0}; glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
                gGLIRLabel = nil;
                pixel = [NSString stringWithFormat:@"%02x%02x%02x%02x", px[0], px[1], px[2], px[3]];
                outcome = GLIROutcome(mark, &why);
                glDeleteProgram(p);
            } else if (!templ) [failures addObject:[NSString stringWithFormat:@"%@: %@", file, [err stringByReplacingOccurrencesOfString:@"\n" withString:@" "]]];
            if ([outcome isEqualToString:@"glir"]) glir++;
            else if ([outcome isEqualToString:@"glvm"]) glvm++;
            else if ([outcome isEqualToString:@"apple"]) apple++;
            else if (p) none++;
            if ([outcome isEqualToString:@"glvm"] || [outcome isEqualToString:@"apple"]) {
                [gaps addObject:[NSString stringWithFormat:@"%@ %@: %@", file, outcome, why ?: @"?"]];
                NSString *key = why.length > 80 ? [why substringToIndex:80] : (why ?: @"?");
                reasons[key] = @([reasons[key] unsignedIntegerValue] + 1);
            }
            GSPostRecord(@{@"kind": @"glsl-corpus", @"file": file, @"es3": @(es3), @"template": @(templ), @"compiled": @(comp), @"linked": @(p != 0),
                           @"glir": outcome, @"why": why ?: @"", @"pixel": pixel, @"error": err ?: @""});
            glDeleteTextures(8, texs);
            CTargetFree(t);
        }
    }
    [EAGLContext setCurrentContext:nil];
    NSString *summary = [NSString stringWithFormat:@"%lu programs (%lu templates): %lu compiled, %lu linked; GL IR: %lu ours, %lu GLVM fallback, %lu refused, %lu not seen",
                         (unsigned long)n, (unsigned long)templates, (unsigned long)compiled, (unsigned long)linked, (unsigned long)glir,
                         (unsigned long)glvm, (unsigned long)apple, (unsigned long)none];
    GSResult *r = (glvm || apple) ? [GSResult fail:summary] : [GSResult info:summary];
    if (reasons.count) r.message = [r.message stringByAppendingFormat:@" | refusals: %@", [[reasons.allKeys sortedArrayUsingSelector:@selector(compare:)]
                                                                                            componentsJoinedByString:@"; "]];
    r.details[@"gaps"] = gaps;
    r.details[@"failures"] = failures;
    r.details[@"reasons"] = reasons;
    return r;
}

// ---- OpenGL's clip volume and depth range ------------------------------------------------------------------------------------------
// The video app's quad sits at clip z = -w (an orthographic MVP: the GL near plane), which Vulkan's 0 <= z <= w clipped away (Root-425).
// Three strips under an orthographic MVP: z = -1 (near plane) and z = +1 (far plane) must draw, z = -1.05 (in front of the near plane)
// must be clipped. Then gl_FragCoord.z of quads at z = -0.5 and +0.5 under glDepthRange(0, 1) (0.25, 0.75), and z = 0 under
// glDepthRange(0.2, 0.6) (0.4): the window depth OpenGL gives.
static GSResult *GLClip(BOOL drawable) {
    EAGLContext *ctx = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES2];
    if (!ctx) return [GSResult fail:@"no ES2 context"];
    [EAGLContext setCurrentContext:ctx];
    const int W = 96, H = 32;
    GLuint fbo = 0, rb = 0; CAEAGLLayer *layer = nil;
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenRenderbuffers(1, &rb); glBindRenderbuffer(GL_RENDERBUFFER, rb);
    if (drawable) {
        layer = [CAEAGLLayer layer]; layer.frame = CGRectMake(0, 0, W, H); layer.contentsScale = 1; layer.opaque = YES;
        UIWindowScene *sc = (UIWindowScene *)UIApplication.sharedApplication.connectedScenes.allObjects.firstObject;
        [sc.windows.firstObject.layer addSublayer:layer];
        if (![ctx renderbufferStorage:GL_RENDERBUFFER fromDrawable:layer]) { [layer removeFromSuperlayer]; [EAGLContext setCurrentContext:nil]; return [GSResult fail:@"no drawable storage"]; }
    } else glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, W, H);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    NSString *err = nil;
    GLuint solid = CProgram(@"attribute vec2 elden_pos; uniform mat4 uMvp; uniform float uZ; void main(){ gl_Position = uMvp * vec4(elden_pos, uZ, 1.0); }",
                            @"precision mediump float; void main(){ gl_FragColor = vec4(1.0, 1.0, 0.0, 1.0); }", &err, NULL);
    GLuint depth = solid ? CProgram(@"attribute vec2 elden_pos; uniform float uZ; void main(){ gl_Position = vec4(elden_pos, uZ, 1.0); }",
                                    @"precision highp float; void main(){ gl_FragColor = vec4(gl_FragCoord.z, 0.0, 0.0, 1.0); }", &err, NULL) : 0;
    NSMutableArray *bad = [NSMutableArray array], *got = [NSMutableArray array];
    if (solid && depth) {
        glViewport(0, 0, W, H); glClearColor(0, 0, 1, 1); glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(solid);
        // The video app's orthographic MVP (z' = -2 z - 1 w: z = 0 lands on the near plane), with a z of our own on top: the strip's
        // clip z is -2 uZ - 1.
        static const GLfloat mvp[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, -2, 0, 0, 0, -1, 1};
        glUniformMatrix4fv(glGetUniformLocation(solid, "uMvp"), 1, GL_FALSE, mvp);
        // uZ = 0 -> clip z -1 (near plane), uZ = -1 -> +1 (far plane), uZ = 0.025 -> -1.05 (in front: clipped).
        const GLfloat zs[3] = {0.0f, -1.0f, 0.025f};
        const char *names[3] = {"near plane z=-w", "far plane z=+w", "z=-1.05w"};
        for (int k = 0; k < 3; k++) {
            const GLfloat x0 = -1.0f + k * (2.0f / 3.0f), x1 = x0 + 2.0f / 3.0f;
            const GLfloat q[] = {x0, -1, x1, -1, x0, 1, x1, 1};
            glUniform1f(glGetUniformLocation(solid, "uZ"), zs[k]);
            glBindBuffer(GL_ARRAY_BUFFER, 0); glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, q);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
        glDisableVertexAttribArray(0);
        for (int k = 0; k < 3; k++) {
            uint8_t px[4] = {0}; glReadPixels(W / 6 + k * (W / 3), H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            const BOOL drawn = px[0] > 247 && px[1] > 247 && px[2] < 8, clear = px[0] < 8 && px[1] < 8 && px[2] > 247;
            [got addObject:[NSString stringWithFormat:@"%s %s", names[k], drawn ? "drawn" : clear ? "clipped" : "other"]];
            if (k < 2 ? !drawn : !clear) [bad addObject:[NSString stringWithFormat:@"%s: %u,%u,%u (want %s)", names[k], px[0], px[1], px[2], k < 2 ? "yellow" : "blue, clipped"]];
        }
        // The window depth: gl_FragCoord.z.
        glUseProgram(depth);
        struct { GLfloat z, near, far, want; } cases[3] = {{-0.5f, 0, 1, 0.25f}, {0.5f, 0, 1, 0.75f}, {0.0f, 0.2f, 0.6f, 0.4f}};
        for (int k = 0; k < 3; k++) {
            glDepthRangef(cases[k].near, cases[k].far);
            glClear(GL_COLOR_BUFFER_BIT);
            glUniform1f(glGetUniformLocation(depth, "uZ"), cases[k].z);
            CQuad(0);
            uint8_t px[4] = {0}; glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            const int want = (int)lroundf(cases[k].want * 255.0f);
            [got addObject:[NSString stringWithFormat:@"z %.2f range %.1f-%.1f -> %u", cases[k].z, cases[k].near, cases[k].far, px[0]]];
            if (abs(px[0] - want) > 3) [bad addObject:[NSString stringWithFormat:@"gl_FragCoord.z at z %.2f, glDepthRange(%.1f, %.1f): %u (want %d)",
                                                       cases[k].z, cases[k].near, cases[k].far, px[0], want]];
        }
        glDepthRangef(0, 1);
    } else [bad addObject:err ?: @"program"];
    if (solid) glDeleteProgram(solid);
    if (depth) glDeleteProgram(depth);
    glDeleteRenderbuffers(1, &rb); glDeleteFramebuffers(1, &fbo);
    [EAGLContext setCurrentContext:nil];
    if (layer) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [layer removeFromSuperlayer]; });
    NSString *msg = [got componentsJoinedByString:@", "];
    return bad.count ? [GSResult fail:[NSString stringWithFormat:@"%@ | %@", [bad componentsJoinedByString:@"; "], msg]] : [GSResult pass:msg];
}

static void CReg(NSString *name, double t, GSTestBlock b) {
    GSRegister(@"gles", name, t, ^GSResult * {
        GLMissingHook(); GLPipelineHook();
        return b();
    });
}
void GSRegisterGLCorpusTests(void) {
    CReg(@"sampler-arg-phi-fbo", 30, ^GSResult * { return SamplerArgPhi(); });
    CReg(@"bili-video-blur-fbo", 60, ^GSResult * { return BiliVideoBlur(); });
    CReg(@"glsl-corpus-bili", 900, ^GSResult * { return Corpus(); });
    CReg(@"gl-clip-depth-fbo", 30, ^GSResult * { return GLClip(NO); });
    CReg(@"gl-clip-depth-drawable", 30, ^GSResult * {
        __block GSResult *r = nil;
        if ([NSThread isMainThread]) return GLClip(YES);
        dispatch_sync(dispatch_get_main_queue(), ^{ r = GLClip(YES); });
        return r;
    });
}
