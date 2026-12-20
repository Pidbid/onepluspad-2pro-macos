// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Adreno830Stitch.h"
#include <cassert>
#include <cstdio>

int main() {
    @autoreleasepool {
        NSSet *functions = [NSSet setWithArray:@[@"load", @"sum", @"store"]];
        NSString *text = @"DAGS { prefix { ALWAYS_INLINE; NODE(a):FUNCTION(load), INPUT(12);"
                          "OUTPUT(b):FUNCTION(sum), NODE(a), NODE(a); }"
                          "postfix { NODE(a):FUNCTION(store), INPUT(0); } }";
        auto graphs = adreno830::StitchReader(text).read(functions);
        assert(graphs.count == 2 && [graphs[0].functionName isEqual:@"prefix"]);
        assert(graphs[0].attributes.count == 1 && [graphs[0].outputNode.name isEqual:@"sum"]);
        auto args = graphs[0].outputNode.arguments;
        assert(args.count == 2 && args[0] == args[1] && args[0] == graphs[0].nodes[0]);
        auto input = (MTLFunctionStitchingInputNode *)graphs[0].nodes[0].arguments[0];
        assert(input.argumentIndex == 12);
        assert(!graphs[1].outputNode && [graphs[1].nodes.lastObject.name isEqual:@"store"]);
        for (NSString *invalid in @[@"DAGS {}", @"DAGS { f { NODE(a):FUNCTION(missing); } }",
                @"DAGS { f { NODE(a):FUNCTION(sum), NODE(a); } }",
                @"DAGS { f { NODE(a):FUNCTION(load), INPUT(4294967296); } }",
                @"DAGS { f { NODE(a):FUNCTION(load), INPUT(1x); } }",
                @"DAGS { f { NODE(a):FUNCTION(load); NODE(a):FUNCTION(store); } }",
                @"DAGS { f { NODE(a):FUNCTION(load); } f { NODE(b):FUNCTION(load); } }",
                @"DAGS { f { NODE(a):FUNCTION(load); } g { NODE(b):FUNCTION(sum), NODE(a); } }",
                @"DAGS { f { OUTPUT(a):FUNCTION(load); OUTPUT(b):FUNCTION(store); } }",
                @"DAGS { f { NODE(a):FUNCTION(load); } } extra", @"DAGS { f { NODE(a):FUNCTION(load);"]) {
            assert(!adreno830::StitchReader(invalid).read(functions));
        }
        std::puts("Metal stitching: shared dependency, void output, graph scope and malformed DAGs passed");
    }
}
