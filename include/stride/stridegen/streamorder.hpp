#ifndef STRIDE_STRIDEGEN_STREAMORDER_HPP
#define STRIDE_STRIDEGEN_STREAMORDER_HPP

#include "stride/parser/ast.h"
#include "stride/parser/langerror.h"

#include <string>
#include <vector>

namespace strd {

// What the stream scheduler decided, written for people: for each module and
// domain with streams in the program's own files, the streams in the order
// they run, each with its source line, what it reads and writes, and its
// place in the text when the scheduler moved it. The tree must have been
// through CodeResolver (ConnectionAndDependencyAnalyzer's streamStages).
class StreamOrder {
public:
  // includeLibrary: also the modules of strideroot and other imported files
  static std::string report(const ASTNode &tree, bool includeLibrary = false);

  // Streams that are legal but easy to misread, as warnings
  // (doc/compiler/stream-order-plan.md, step 4), for the same containers:
  //   - PreviousTickRead, at a stream that reads an entity a stream below it
  //     writes (and that it doesn't write itself first);
  //   - SeveralWriters, at each stream that writes an entity an earlier
  //     stream also writes.
  static std::vector<LangError> warnings(const ASTNode &tree,
                                         bool includeLibrary = false);
};

} // namespace strd

#endif // STRIDE_STRIDEGEN_STREAMORDER_HPP
