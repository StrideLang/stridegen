#include "stride/stridegen/streamorder.hpp"

#include "stride/parser/arraynode.h"
#include "stride/parser/declarationnode.h"
#include "stride/parser/entitynode.h"
#include "stride/parser/functionnode.h"
#include "stride/parser/propertynode.h"
#include "stride/parser/streamnode.h"
#include "stride/parser/valuenode.h"
#include "stride/utils/astquery.h"

#include <algorithm>
#include <map>
#include <set>
#include <sstream>
#include <tuple>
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

// What the streams of a state machine read and write, worked out from
// their text: the analyzer doesn't give state hooks reads and writes. Only
// entities declared at the top level count, and a module or reaction call
// counts with what its own streams read and write.
struct Effects {
  std::set<std::string> reads;
  std::set<std::string> writes;
};

class EffectFinder {
public:
  explicit EffectFinder(const ASTNode &tree) : m_tree(tree) {
    for (const auto &child : tree->getChildren()) {
      if (!child || (child->getNodeType() != AST::Declaration &&
                     child->getNodeType() != AST::ArrayDeclaration)) {
        continue;
      }
      auto decl = std::static_pointer_cast<DeclarationNode>(child);
      const std::string type = decl->getEntityType();
      if (type == "signal" || type == "switch" || type == "trigger" ||
          type == "string" || type == "buffer") {
        m_globals.insert(decl->getName());
      } else if (type == "module" || type == "reaction") {
        m_callables[decl->getName()] = decl;
      }
    }
  }

  Effects ofStream(const ASTNode &stream) {
    Effects fx;
    if (!stream || stream->getNodeType() != AST::Stream) {
      return fx;
    }
    StreamNodeIterator it(std::static_pointer_cast<StreamNode>(stream));
    bool first = true;
    while (it.hasNext()) {
      ASTNode node = it.next();
      if (!node) {
        continue;
      }
      if (first) {
        first = false;
        readsOf(node, fx);
        continue;
      }
      if (node->getNodeType() == AST::Entity) {
        addWrite(std::static_pointer_cast<EntityNode>(node)->getName(), fx);
      } else if (node->getNodeType() == AST::Array) {
        auto element = std::static_pointer_cast<ArrayNode>(node);
        addWrite(element->getName(), fx);
        if (element->index()) {
          readsOf(element->index(), fx);
        }
      } else {
        readsOf(node, fx);
      }
    }
    return fx;
  }

  Effects ofList(const ASTNode &list) {
    Effects fx;
    if (!list) {
      return fx;
    }
    for (const auto &stream : list->getChildren()) {
      merge(ofStream(stream), fx);
    }
    return fx;
  }

  // Only what the modules and reactions the stream calls read and write
  Effects ofCalls(const ASTNode &stream) {
    Effects fx;
    if (!stream || stream->getNodeType() != AST::Stream) {
      return fx;
    }
    StreamNodeIterator it(std::static_pointer_cast<StreamNode>(stream));
    while (it.hasNext()) {
      ASTNode node = it.next();
      if (node && node->getNodeType() == AST::Function) {
        merge(ofCallable(std::static_pointer_cast<FunctionNode>(node)->getName()),
              fx);
      }
    }
    return fx;
  }

  std::set<std::string> readsOfNode(const ASTNode &node) {
    Effects fx;
    readsOf(node, fx);
    return fx.reads;
  }

  // The names in the indices of the elements a stream writes, any scope
  std::set<std::string> indexNamesOfTargets(const ASTNode &stream) {
    std::set<std::string> names;
    if (!stream || stream->getNodeType() != AST::Stream) {
      return names;
    }
    StreamNodeIterator it(std::static_pointer_cast<StreamNode>(stream));
    bool first = true;
    while (it.hasNext()) {
      ASTNode node = it.next();
      if (first) {
        first = false;
        continue;
      }
      if (node && node->getNodeType() == AST::Array) {
        collectNames(std::static_pointer_cast<ArrayNode>(node)->index(),
                     names);
      }
    }
    return names;
  }

private:
  static void collectNames(const ASTNode &node, std::set<std::string> &names) {
    if (!node) {
      return;
    }
    if (node->getNodeType() == AST::Entity) {
      names.insert(std::static_pointer_cast<EntityNode>(node)->getName());
      return;
    }
    if (node->getNodeType() == AST::Array) {
      auto element = std::static_pointer_cast<ArrayNode>(node);
      names.insert(element->getName());
      collectNames(element->index(), names);
      return;
    }
    for (const auto &child : node->getChildren()) {
      collectNames(child, names);
    }
  }

  void addWrite(const std::string &name, Effects &fx) {
    if (m_globals.count(name)) {
      fx.writes.insert(name);
    }
  }

  static void merge(const Effects &from, Effects &into) {
    into.reads.insert(from.reads.begin(), from.reads.end());
    into.writes.insert(from.writes.begin(), from.writes.end());
  }

  void readsOf(const ASTNode &node, Effects &fx) {
    if (!node) {
      return;
    }
    switch (node->getNodeType()) {
    case AST::Entity: {
      const std::string name =
          std::static_pointer_cast<EntityNode>(node)->getName();
      if (m_globals.count(name)) {
        fx.reads.insert(name);
      }
      return;
    }
    case AST::Array: {
      auto element = std::static_pointer_cast<ArrayNode>(node);
      if (m_globals.count(element->getName())) {
        fx.reads.insert(element->getName());
      }
      readsOf(element->index(), fx);
      return;
    }
    case AST::Function: {
      auto call = std::static_pointer_cast<FunctionNode>(node);
      for (const auto &property : call->getProperties()) {
        if (property) {
          readsOf(property->getValue(), fx);
        }
      }
      merge(ofCallable(call->getName()), fx);
      return;
    }
    default:
      for (const auto &child : node->getChildren()) {
        readsOf(child, fx);
      }
    }
  }

  Effects ofCallable(const std::string &name) {
    auto cached = m_callableEffects.find(name);
    if (cached != m_callableEffects.end()) {
      return cached->second;
    }
    auto decl = m_callables.find(name);
    if (decl == m_callables.end() || !m_visiting.insert(name).second) {
      return {};
    }
    // A name the module declares itself is its own, not the global one
    std::set<std::string> locals;
    if (auto blocks = decl->second->getPropertyValue("blocks")) {
      for (const auto &block : blocks->getChildren()) {
        if (block && (block->getNodeType() == AST::Declaration ||
                      block->getNodeType() == AST::ArrayDeclaration)) {
          locals.insert(
              std::static_pointer_cast<DeclarationNode>(block)->getName());
        }
      }
    }
    Effects fx = ofList(decl->second->getPropertyValue("streams"));
    for (const auto &local : locals) {
      fx.reads.erase(local);
      fx.writes.erase(local);
    }
    m_visiting.erase(name);
    m_callableEffects[name] = fx;
    return fx;
  }

  ASTNode m_tree;
  std::set<std::string> m_globals;
  std::map<std::string, std::shared_ptr<DeclarationNode>> m_callables;
  std::map<std::string, Effects> m_callableEffects;
  std::set<std::string> m_visiting;
};

struct HookStream {
  ASTNode stream;
  Effects fx;
};

struct TransitionInfo {
  std::shared_ptr<DeclarationNode> decl;
  std::set<std::string> guardReads;
  std::string guardText;
  bool triggerOnGuard = false;
  bool generator = false;
  std::string target;
  std::vector<HookStream> onTransition;
};

struct StateInfo {
  std::shared_ptr<DeclarationNode> decl;
  std::string parent;
  std::vector<std::string> children;
  std::string initial;
  std::map<std::string, std::vector<HookStream>> hooks;
  std::vector<TransitionInfo> transitions;
};

std::vector<HookStream> hookStreams(const ASTNode &list, EffectFinder &finder) {
  std::vector<HookStream> streams;
  if (!list) {
    return streams;
  }
  for (const auto &stream : list->getChildren()) {
    if (stream && stream->getNodeType() == AST::Stream) {
      streams.push_back({stream, finder.ofStream(stream)});
    }
  }
  return streams;
}

bool onSwitch(const ASTNode &value) {
  return value && value->getNodeType() == AST::Switch &&
         std::static_pointer_cast<ValueNode>(value)->getSwitchValue();
}

// The state machine warnings of step 5 of the stream order plan; the
// order they rely on is section 4 of state_machines.md
void stateMachineWarnings(const ASTNode &tree, bool includeLibrary,
                          std::vector<LangError> &found) {
  EffectFinder finder(tree);
  const std::string programFile = normalizedPath(tree->getFilename());
  std::map<std::string, StateInfo> states;
  std::map<std::string, std::shared_ptr<DeclarationNode>> declarations;
  for (const auto &child : tree->getChildren()) {
    if (child && child->getNodeType() == AST::Declaration) {
      auto decl = std::static_pointer_cast<DeclarationNode>(child);
      declarations[decl->getName()] = decl;
    }
  }
  for (const auto &entry : declarations) {
    const auto &decl = entry.second;
    if (!ASTQuery::isStateNode(decl, {}, tree)) {
      continue;
    }
    StateInfo info;
    info.decl = decl;
    if (auto list = decl->getPropertyValue("states")) {
      for (const auto &child : list->getChildren()) {
        const std::string name = ASTQuery::getNodeName(child);
        if (!name.empty()) {
          info.children.push_back(name);
        }
      }
    }
    if (auto initial = decl->getPropertyValue("initialState")) {
      info.initial = ASTQuery::getNodeName(initial);
    }
    for (const char *hook : {"updateGuard", "onEntry", "onProcess"}) {
      info.hooks[hook] = hookStreams(decl->getPropertyValue(hook), finder);
    }
    if (auto list = decl->getPropertyValue("transitions")) {
      for (const auto &child : list->getChildren()) {
        std::shared_ptr<DeclarationNode> tDecl;
        if (child && child->getNodeType() == AST::Declaration) {
          tDecl = std::static_pointer_cast<DeclarationNode>(child);
        } else if (child && child->getNodeType() == AST::Entity) {
          auto ref = declarations.find(ASTQuery::getNodeName(child));
          if (ref != declarations.end()) {
            tDecl = ref->second;
          }
        }
        if (!tDecl) {
          continue;
        }
        TransitionInfo t;
        t.decl = tDecl;
        auto guard = tDecl->getPropertyValue("guard");
        if (guard && guard->getNodeType() != AST::None) {
          t.guardReads = finder.readsOfNode(guard);
          t.guardText = oneLine(guard);
        }
        t.triggerOnGuard = onSwitch(tDecl->getPropertyValue("triggerOnGuard"));
        t.generator = ASTQuery::isGenerator(tDecl);
        if (auto target = tDecl->getPropertyValue("targetState")) {
          t.target = ASTQuery::getNodeName(target);
        }
        t.onTransition =
            hookStreams(tDecl->getPropertyValue("onTransition"), finder);
        info.transitions.push_back(std::move(t));
      }
    }
    states[decl->getName()] = std::move(info);
  }
  for (auto &entry : states) {
    for (const auto &child : entry.second.children) {
      auto it = states.find(child);
      if (it != states.end()) {
        it->second.parent = entry.first;
      }
    }
  }

  auto ancestry = [&](const std::string &name) {
    std::vector<std::string> chain;
    std::set<std::string> seen;
    for (std::string cur = name; !cur.empty() && states.count(cur) &&
                                 seen.insert(cur).second;
         cur = states[cur].parent) {
      chain.push_back(cur);
    }
    return chain;
  };
  auto descendants = [&](const std::string &name) {
    std::vector<std::string> all;
    std::vector<std::string> todo = states[name].children;
    std::set<std::string> seen;
    while (!todo.empty()) {
      const std::string cur = todo.back();
      todo.pop_back();
      if (!states.count(cur) || !seen.insert(cur).second) {
        continue;
      }
      all.push_back(cur);
      for (const auto &child : states[cur].children) {
        todo.push_back(child);
      }
    }
    return all;
  };
  // The leaf a transition into a state ends in: its initial states down
  auto enteredChain = [&](const std::string &name) {
    std::vector<std::string> chain;
    std::set<std::string> seen;
    for (std::string cur = name; !cur.empty() && states.count(cur) &&
                                 seen.insert(cur).second;
         cur = states[cur].initial) {
      chain.push_back(cur);
    }
    return chain;
  };
  auto updateGuardWrites = [&](const std::vector<std::string> &chain,
                               const std::string &name) {
    for (const auto &state : chain) {
      for (const auto &hook : states[state].hooks["updateGuard"]) {
        if (hook.fx.writes.count(name)) {
          return true;
        }
      }
    }
    return false;
  };
  auto inProgram = [&](const ASTNode &node) {
    return includeLibrary ||
           normalizedPath(node->getFilename()) == programFile;
  };
  std::set<std::tuple<int, int, std::string, int>> reported;
  auto report = [&](LangError::ErrorType type, const ASTNode &at,
                    std::vector<std::string> tokens) {
    if (!inProgram(at) ||
        !reported
             .insert({at->getLine(), at->getColumn(), tokens[0],
                      static_cast<int>(type)})
             .second) {
      return;
    }
    found.push_back(warningAt(type, at, std::move(tokens)));
  };

  for (auto &entry : states) {
    const std::string &name = entry.first;
    StateInfo &state = entry.second;
    const auto chain = ancestry(name);

    // onProcess runs after the guards of the active state's ancestry
    for (const auto &writer : state.hooks["onProcess"]) {
      for (const auto &written : writer.fx.writes) {
        if (updateGuardWrites(chain, written)) {
          continue;
        }
        for (const auto &holder : chain) {
          for (const auto &t : states[holder].transitions) {
            if (t.guardReads.count(written)) {
              report(LangError::GuardBeforeProcess, writer.stream,
                     {written, name, t.decl->getName(),
                      std::to_string(t.decl->getLine())});
            }
          }
        }
      }
    }

    // A parent's updateGuard runs before its children's
    std::set<std::string> ownWrites;
    for (const auto &hook : state.hooks["updateGuard"]) {
      ownWrites.insert(hook.fx.writes.begin(), hook.fx.writes.end());
    }
    for (const auto &reader : state.hooks["updateGuard"]) {
      for (const auto &read : reader.fx.reads) {
        if (ownWrites.count(read)) {
          continue;
        }
        for (const auto &child : descendants(name)) {
          for (const auto &writer : states[child].hooks["updateGuard"]) {
            if (writer.fx.writes.count(read)) {
              report(LangError::ParentGuardReadsChild, reader.stream,
                     {read, name, child,
                      std::to_string(writer.stream->getLine())});
            }
          }
        }
      }
    }

    // What a transition writes on its way in, a guard checked only from
    // the next tick sees
    for (const auto &t : state.transitions) {
      if (t.target.empty() || !states.count(t.target)) {
        continue;
      }
      const auto entered = enteredChain(t.target);
      const auto active = ancestry(entered.back());
      std::vector<std::pair<std::string, const HookStream *>> writers;
      for (const auto &hook : t.onTransition) {
        writers.push_back({"onTransition of " + t.decl->getName(), &hook});
      }
      for (const auto &enteredState : entered) {
        for (const auto &hook : states[enteredState].hooks["onEntry"]) {
          writers.push_back({"onEntry of " + enteredState, &hook});
        }
      }
      for (const auto &writer : writers) {
        for (const auto &written : writer.second->fx.writes) {
          if (updateGuardWrites(active, written)) {
            continue;
          }
          for (const auto &holder : active) {
            for (const auto &u : states[holder].transitions) {
              if (u.triggerOnGuard && u.guardReads.count(written)) {
                report(LangError::GuardSeesEntryNextTick,
                       writer.second->stream,
                       {written, writer.first, u.decl->getName(),
                        std::to_string(u.decl->getLine()), t.target});
              }
            }
          }
        }
      }
    }

    // Two transitions that can hold together: only the plain case of the
    // same guard, where the first fires by itself. Moves the host chooses
    // between (Accept and Decline) are requested one at a time.
    for (size_t i = 0; i < state.transitions.size(); ++i) {
      const auto &first = state.transitions[i];
      if (first.generator || first.guardText.empty() || !first.triggerOnGuard) {
        continue;
      }
      for (size_t j = i + 1; j < state.transitions.size(); ++j) {
        const auto &second = state.transitions[j];
        if (second.generator || second.guardText != first.guardText) {
          continue;
        }
        if (!inProgram(first.decl)) {
          continue;
        }
        LangError note =
            warningAt(LangError::SameGuard, first.decl,
                      {first.decl->getName(), second.decl->getName(),
                       std::to_string(second.decl->getLine()), name});
        note.severity = LangError::Info;
        found.push_back(std::move(note));
      }
    }
  }
}

} // namespace

std::vector<LangError> StreamOrder::warnings(const ASTNode &tree,
                                             bool includeLibrary) {
  std::vector<LangError> found;
  if (!tree) {
    return found;
  }
  EffectFinder finder(tree);
  std::set<std::string> triggers;
  for (const auto &child : tree->getChildren()) {
    if (child && child->getNodeType() == AST::Declaration &&
        std::static_pointer_cast<DeclarationNode>(child)->getEntityType() ==
            "trigger") {
      triggers.insert(
          std::static_pointer_cast<DeclarationNode>(child)->getName());
    }
  }
  for (const auto &streams : containersInTextOrder(tree, includeLibrary)) {
    std::vector<std::set<std::string>> reads;
    std::vector<std::set<std::string>> writes;
    std::vector<std::vector<Target>> targets;
    for (const auto &stream : streams) {
      reads.push_back(nameSet(stream->getCompilerProperty("reads")));
      writes.push_back(nameSet(stream->getCompilerProperty("writes")));
      targets.push_back(targetsOf(stream, writes.back()));
      // What a called reaction or module reads and writes inside counts
      // too: a reaction runs where its stream is
      const Effects fx = finder.ofCalls(stream);
      reads.back().insert(fx.reads.begin(), fx.reads.end());
      writes.back().insert(fx.writes.begin(), fx.writes.end());
      // The index of a written element is read, not written
      // (X >> Flags[Index]), though the analyzer lists it with the writes
      for (const auto &index : finder.indexNamesOfTargets(stream)) {
        const bool target =
            std::any_of(targets.back().begin(), targets.back().end(),
                        [&](const Target &t) { return t.name == index; });
        if (!target && !fx.writes.count(index)) {
          writes.back().erase(index);
          reads.back().insert(index);
        }
      }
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
          // A trigger written below is cleared before this stream runs again
          const bool trigger = triggers.count(name) > 0;
          if ((trigger || !reads[j].count(name)) &&
              reported.insert(name).second) {
            found.push_back(warningAt(
                trigger ? LangError::TriggerSetBelow
                        : LangError::PreviousTickRead,
                streams[i], {name, std::to_string(streams[j]->getLine())}));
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
  stateMachineWarnings(tree, includeLibrary, found);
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
