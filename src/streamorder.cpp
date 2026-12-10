#include "stride/stridegen/streamorder.hpp"

#include "stride/parser/arraynode.h"
#include "stride/parser/declarationnode.h"
#include "stride/parser/entitynode.h"
#include "stride/parser/streamnode.h"
#include "stride/parser/valuenode.h"
#include "stride/utils/astquery.h"

#include <algorithm>
#include <map>
#include <set>
#include <sstream>
#include <vector>

namespace strd {

namespace {

std::string normalizedPath(std::string path) {
  std::replace(path.begin(), path.end(), '\\', '/');
  return path;
}

// One line of the stream's text, whitespace runs collapsed
std::string oneLine(const ASTNode &stream) {
  std::string text = stream->toText();
  std::string out;
  bool space = false;
  for (char c : text) {
    if (c == '\n' || c == '\r' || c == '\t' || c == ' ') {
      space = !out.empty();
      continue;
    }
    if (space) {
      out += ' ';
      space = false;
    }
    out += c;
  }
  return out;
}

std::string nameList(const ASTNode &list) {
  std::string out;
  if (!list) {
    return out;
  }
  for (const auto &child : list->getChildren()) {
    const std::string name = ASTQuery::getNodeName(child);
    if (name.empty()) {
      continue;
    }
    out += (out.empty() ? "" : ", ") + name;
  }
  return out;
}

std::string ordinal(size_t n) {
  const size_t lastTwo = n % 100;
  const char *suffix = "th";
  if (lastTwo < 11 || lastTwo > 13) {
    switch (n % 10) {
    case 1:
      suffix = "st";
      break;
    case 2:
      suffix = "nd";
      break;
    case 3:
      suffix = "rd";
      break;
    default:
      break;
    }
  }
  return std::to_string(n) + suffix;
}

struct Entry {
  ASTNode stream;
  double stageRate = -1.0;
};

std::set<std::string> nameSet(const ASTNode &list) {
  std::set<std::string> names;
  if (!list) {
    return names;
  }
  for (const auto &child : list->getChildren()) {
    const std::string name = ASTQuery::getNodeName(child);
    if (!name.empty()) {
      names.insert(name);
    }
  }
  return names;
}

// The streams of each module and domain that has streams, in text order;
// only those with a stream in the program's file unless includeLibrary
std::vector<std::vector<ASTNode>> containersInTextOrder(const ASTNode &tree,
                                                        bool includeLibrary) {
  std::vector<std::vector<ASTNode>> containers;
  const std::string programFile = normalizedPath(tree->getFilename());
  for (const auto &child : tree->getChildren()) {
    if (!child || (child->getNodeType() != AST::Declaration &&
                   child->getNodeType() != AST::ArrayDeclaration)) {
      continue;
    }
    auto stages = std::static_pointer_cast<DeclarationNode>(child)
                      ->getCompilerProperty("streamStages");
    if (!stages) {
      continue;
    }
    std::vector<ASTNode> streams;
    bool inProgram = false;
    for (const auto &stage : stages->getChildren()) {
      for (const auto &stream : stage->getChildren()) {
        if (stream) {
          streams.push_back(stream);
          inProgram = inProgram ||
                      normalizedPath(stream->getFilename()) == programFile;
        }
      }
    }
    if (streams.empty() || (!includeLibrary && !inProgram)) {
      continue;
    }
    std::stable_sort(streams.begin(), streams.end(),
                     [](const ASTNode &a, const ASTNode &b) {
                       if (a->getLine() != b->getLine()) {
                         return a->getLine() < b->getLine();
                       }
                       return a->getColumn() < b->getColumn();
                     });
    containers.push_back(std::move(streams));
  }
  return containers;
}

// What a stream writes as its own nodes, after the first: a block as its
// name, an element as "Name[index]". Names it writes only through a
// module's properties are left out.
struct Target {
  std::string name;
  std::string key;
  bool whole = true;
};

std::vector<Target> targetsOf(const ASTNode &stream,
                              const std::set<std::string> &written) {
  std::vector<Target> targets;
  if (!stream || stream->getNodeType() != AST::Stream) {
    return targets;
  }
  StreamNodeIterator it(std::static_pointer_cast<StreamNode>(stream));
  bool first = true;
  while (it.hasNext()) {
    ASTNode node = it.next();
    if (first) {
      first = false;
      continue;
    }
    if (!node) {
      continue;
    }
    if (node->getNodeType() == AST::Entity) {
      const std::string name =
          std::static_pointer_cast<EntityNode>(node)->getName();
      if (written.count(name)) {
        targets.push_back({name, name, true});
      }
    } else if (node->getNodeType() == AST::Array) {
      auto element = std::static_pointer_cast<ArrayNode>(node);
      const std::string name = element->getName();
      if (written.count(name)) {
        const std::string index =
            element->index() ? oneLine(element->index()) : std::string();
        targets.push_back({name, name + "[" + index + "]", false});
      }
    }
  }
  return targets;
}

// Two writes collide when they are the same element, or one is the whole
bool collide(const Target &a, const Target &b) {
  return a.name == b.name && (a.whole || b.whole || a.key == b.key);
}

LangError warningAt(LangError::ErrorType type, const ASTNode &stream,
                    std::vector<std::string> tokens) {
  LangError warning;
  warning.type = type;
  warning.severity = LangError::Warning;
  warning.errorTokens = std::move(tokens);
  warning.filename = stream->getFilename();
  warning.lineNumber = stream->getLine();
  warning.columnNumber = stream->getColumn();
  return warning;
}

} // namespace

std::vector<LangError> StreamOrder::warnings(const ASTNode &tree,
                                             bool includeLibrary) {
  std::vector<LangError> found;
  if (!tree) {
    return found;
  }
  for (const auto &streams : containersInTextOrder(tree, includeLibrary)) {
    std::vector<std::set<std::string>> reads;
    std::vector<std::set<std::string>> writes;
    std::vector<std::vector<Target>> targets;
    for (const auto &stream : streams) {
      reads.push_back(nameSet(stream->getCompilerProperty("reads")));
      writes.push_back(nameSet(stream->getCompilerProperty("writes")));
      targets.push_back(targetsOf(stream, writes.back()));
    }
    for (size_t i = 0; i < streams.size(); ++i) {
      // A read of what the stream writes itself is of its own value. A
      // later writer that reads the name too updates it from its last
      // value (Count + 1 >> Count), so reading first is the usual idiom.
      std::set<std::string> reported;
      for (const auto &name : reads[i]) {
        if (writes[i].count(name)) {
          continue;
        }
        // Written above as well, the read sees this tick's earlier value
        bool writtenAbove = false;
        for (size_t k = 0; k < i && !writtenAbove; ++k) {
          writtenAbove = writes[k].count(name) > 0;
        }
        if (writtenAbove) {
          continue;
        }
        for (size_t j = i + 1; j < streams.size(); ++j) {
          if (!writes[j].count(name)) {
            continue;
          }
          if (!reads[j].count(name) && reported.insert(name).second) {
            found.push_back(warningAt(
                LangError::PreviousTickRead, streams[i],
                {name, std::to_string(streams[j]->getLine())}));
          }
          break;
        }
      }
      // Streams on one line are the copies a broadcast expands into
      std::set<std::string> reportedWrites;
      for (const auto &target : targets[i]) {
        for (size_t j = i; j-- > 0;) {
          if (streams[j]->getLine() == streams[i]->getLine()) {
            continue;
          }
          const bool hit =
              std::any_of(targets[j].begin(), targets[j].end(),
                          [&](const Target &t) { return collide(t, target); });
          if (hit) {
            // A value read before it is overwritten was used, as in
            // X >> Clip() >> X or a first-sample default refined below
            bool readBetween = false;
            for (size_t k = j + 1; k <= i && !readBetween; ++k) {
              readBetween = reads[k].count(target.name) > 0;
            }
            if (!readBetween && reportedWrites.insert(target.name).second) {
              found.push_back(warningAt(
                  LangError::SeveralWriters, streams[i],
                  {target.name, std::to_string(streams[j]->getLine())}));
            }
            break;
          }
        }
      }
    }
  }
  return found;
}

std::string StreamOrder::report(const ASTNode &tree, bool includeLibrary) {
  std::ostringstream out;
  if (!tree) {
    return {};
  }
  const std::string programFile = normalizedPath(tree->getFilename());

  for (const auto &child : tree->getChildren()) {
    if (!child || (child->getNodeType() != AST::Declaration &&
                   child->getNodeType() != AST::ArrayDeclaration)) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(child);
    auto stages = decl->getCompilerProperty("streamStages");
    if (!stages || stages->getChildren().empty()) {
      continue;
    }

    std::vector<Entry> runOrder;
    bool inProgram = false;
    size_t stageCount = 0;
    for (const auto &stage : stages->getChildren()) {
      double rate = -1.0;
      if (auto rateNode = stage->getCompilerProperty("rate")) {
        rate = std::static_pointer_cast<ValueNode>(rateNode)->toReal();
      }
      ++stageCount;
      for (const auto &stream : stage->getChildren()) {
        if (!stream) {
          continue;
        }
        runOrder.push_back({stream, rate});
        if (normalizedPath(stream->getFilename()) == programFile) {
          inProgram = true;
        }
      }
    }
    if (runOrder.empty() || (!includeLibrary && !inProgram)) {
      continue;
    }

    // The place each stream has in the text
    std::vector<ASTNode> textOrder;
    for (const auto &entry : runOrder) {
      textOrder.push_back(entry.stream);
    }
    std::stable_sort(textOrder.begin(), textOrder.end(),
                     [](const ASTNode &a, const ASTNode &b) {
                       if (a->getLine() != b->getLine()) {
                         return a->getLine() < b->getLine();
                       }
                       return a->getColumn() < b->getColumn();
                     });

    const std::string kind = decl->getEntityType() == "_domainDefinition"
                                 ? "domain"
                                 : decl->getEntityType();
    out << kind << " " << decl->getName() << " ("
        << normalizedPath(decl->getFilename()) << ":" << decl->getLine()
        << "), "
        << runOrder.size() << (runOrder.size() == 1 ? " stream" : " streams")
        << ":\n";

    double currentRate = -2.0;
    for (size_t i = 0; i < runOrder.size(); ++i) {
      const auto &entry = runOrder[i];
      if (stageCount > 1 && entry.stageRate != currentRate) {
        currentRate = entry.stageRate;
        if (currentRate > 0.0) {
          out << "  stage at " << currentRate << " Hz\n";
        } else {
          out << "  stage at the domain's rate\n";
        }
      }
      const auto textPos =
          std::find(textOrder.begin(), textOrder.end(), entry.stream) -
          textOrder.begin();
      out << "  " << (i + 1) << ". line " << entry.stream->getLine() << ": "
          << oneLine(entry.stream);
      if (static_cast<size_t>(textPos) != i) {
        out << "   [written " << ordinal(textPos + 1) << "]";
      }
      out << "\n";
      const std::string reads =
          nameList(entry.stream->getCompilerProperty("reads"));
      const std::string writes =
          nameList(entry.stream->getCompilerProperty("writes"));
      if (!reads.empty() || !writes.empty()) {
        out << "       reads: " << (reads.empty() ? "-" : reads)
            << "   writes: " << (writes.empty() ? "-" : writes) << "\n";
      }
    }
    out << "\n";
  }
  return out.str();
}

} // namespace strd
