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
// One stream in the order it runs, for tools that show the order beside
// the code (Whitebox, the MCP explain tool)
struct StreamOrderEntry {
  ASTNode stream;
  std::string text; // the stream on one line
  std::string filename;
  int line = -1;
  int column = -1;
  int endLine = -1; // the line of its ';', for streams on several lines
  int endColumn = -1;
  size_t textPosition = 0; // its place in the text, from 0
  double rate = -1.0;      // Hz; -1 when it runs at the domain's rate
  std::vector<std::string> reads;
  std::vector<std::string> writes;
};

// A module or domain's streams, in the order they run
struct StreamOrderContainer {
  std::string kind; // "domain", "module", ...
  std::string name;
  std::string filename;
  int line = -1;
  std::vector<StreamOrderEntry> streams;
};

class StreamOrder {
public:
  // includeLibrary: also the modules of strideroot and other imported files
  static std::vector<StreamOrderContainer>
  containers(const ASTNode &tree, bool includeLibrary = false);

  // containers() written for people, as `stride compile --show-order` prints
  static std::string report(const ASTNode &tree, bool includeLibrary = false);

  // Streams that are legal but easy to misread, as warnings
  // (doc/compiler/stream-order-plan.md, step 4), for the same containers:
  //   - PreviousTickRead, at a stream that reads an entity a stream below it
  //     writes (and that it doesn't write itself first);
  //   - SeveralWriters, at each stream that writes an entity an earlier
  //     stream also writes;
  //   - OtherRateRead, at a stream that reads an entity a stream at another
  //     rate writes;
  //   - and the state machine and reaction warnings of step 5.
  // Each warning spans its stream: lineNumber/columnNumber to
  // endLineNumber/endColumnNumber. A PreviousTickRead whose stream can move
  // below the writer without changing any other value has moveBelowLine
  // set: the writer's last line, so the stream goes after all of it.
  static std::vector<LangError> warnings(const ASTNode &tree,
                                         bool includeLibrary = false);
};

} // namespace strd

#endif // STRIDE_STRIDEGEN_STREAMORDER_HPP
