// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <charconv>

namespace adreno830 {
// MPSGraph sends Metal's text form directly instead of a stitched descriptor.
// Translate ordered references to the same nodes used by the native AIR linker.
class StitchReader {
    NSScanner *scanner;
    NSCharacterSet *symbols;

    bool take(NSString *token) { return [scanner scanString:token intoString:nullptr]; }
    NSString *name() {
        NSString *value = nil;
        [scanner scanCharactersFromSet:symbols intoString:&value];
        return value;
    }
    NSString *operand() {
        if (!take(@"(")) return nil;
        NSString *value = name();
        return take(@")") ? value : nil;
    }
    id<MTLFunctionStitchingNode> argument(NSDictionary *nodes) {
        if (take(@"NODE")) {
            NSString *key = operand();
            return key ? nodes[key] : nil;
        }
        if (!take(@"INPUT")) return nil;
        NSString *index = operand();
        if (!index.length) return nil;
        const char *first = index.UTF8String;
        const char *end = first + index.length; // ASCII symbols only
        uint32_t value = 0;
        auto parsed = std::from_chars(first, end, value);
        if (parsed.ec != std::errc{} || parsed.ptr != end) return nil;
        return [[MTLFunctionStitchingInputNode alloc] initWithArgumentIndex:value];
    }
    MTLFunctionStitchingGraph *graph(NSString *symbol, NSSet<NSString *> *functions) {
        if (!take(@"{")) return nil;
        NSArray *attributes = @[];
        if (take(@"ALWAYS_INLINE")) {
            if (!take(@";")) return nil;
            attributes = @[[MTLFunctionStitchingAttributeAlwaysInline new]];
        }
        NSMutableDictionary *nodes = [NSMutableDictionary dictionary];
        NSMutableArray *ordered = [NSMutableArray array];
        MTLFunctionStitchingFunctionNode *output = nil;
        while (!take(@"}")) {
            if (output || nodes.count >= 512) return nil;
            const bool result = take(@"OUTPUT");
            if (!result && !take(@"NODE")) return nil;
            NSString *key = operand();
            if (!key || nodes[key] || !take(@":") || !take(@"FUNCTION")) return nil;
            NSString *callee = operand();
            if (!callee || ![functions containsObject:callee]) return nil;
            NSMutableArray *args = [NSMutableArray array];
            while (take(@",")) {
                id<MTLFunctionStitchingNode> arg = argument(nodes);
                if (!arg) return nil;
                [args addObject:arg];
            }
            if (!take(@";")) return nil;
            auto node = [[MTLFunctionStitchingFunctionNode alloc] initWithName:callee arguments:args controlDependencies:@[]];
            nodes[key] = node;
            [ordered addObject:node];
            if (result) output = node;
        }
        // A void graph ends with a side-effecting NODE instead of OUTPUT.
        if (!ordered.count) return nil;
        return [[MTLFunctionStitchingGraph alloc] initWithFunctionName:symbol nodes:ordered
                                                           outputNode:output attributes:attributes];
    }
public:
    explicit StitchReader(NSString *text) : scanner([NSScanner scannerWithString:text]),
        symbols([NSCharacterSet characterSetWithCharactersInString:@"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.$"]) {
        scanner.caseSensitive = YES;
    }
    NSArray<MTLFunctionStitchingGraph *> *read(NSSet<NSString *> *functions) {
        if (!take(@"DAGS") || !take(@"{")) return nil;
        NSMutableSet *names = [NSMutableSet set];
        NSMutableArray *graphs = [NSMutableArray array];
        while (!take(@"}")) {
            NSString *symbol = name();
            if (!symbol || [names containsObject:symbol]) return nil;
            auto parsed = graph(symbol, functions);
            if (!parsed) return nil;
            [graphs addObject:parsed];
            [names addObject:symbol];
        }
        return scanner.isAtEnd && graphs.count ? graphs : nil;
    }
};
} // namespace adreno830
