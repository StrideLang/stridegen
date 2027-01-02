/*
    Stride is licensed under the terms of the GNU Affero General Public License
   version 3.

    Copyright (C) 2022-2026 Andres Cabrera
    All rights reserved.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU Affero General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU Affero General Public License for more details.

    You should have received a copy of the GNU Affero General Public License
    along with this program.  If not, see <https://www.gnu.org/licenses/>.

    Author: Andres Cabrera
*/

#include "stride/stridegen/resourceresolver.hpp"

#include <algorithm>
#include <cctype>
#include <functional>
#include <limits>

#include "stride/parser/functionnode.h"
#include "stride/parser/valuenode.h"
#include "stride/stridegen/codeanalysis.hpp"
#include "stride/utils/astquery.h"

using namespace strd;

namespace {

// The domain of the block a stream writes last
std::string streamTargetDomain(const std::shared_ptr<StreamNode> &stream,
                               const ASTNode &tree) {
  ASTNode right = stream->getRight();
  ASTNode lastNode = right;
  while (right && right->getNodeType() == AST::Stream) {
    right = std::static_pointer_cast<StreamNode>(right)->getRight();
    if (right) {
      lastNode = right;
    }
  }
  if (!lastNode) {
    return {};
  }
  if (lastNode->getNodeType() == AST::List) {
    for (const auto &elem : lastNode->getChildren()) {
      std::string d = CodeAnalysis::getNodeDomainName(elem, {}, tree);
      if (!d.empty()) {
        return d;
      }
    }
  }
  return CodeAnalysis::getNodeDomainName(lastNode, {}, tree);
}

} // namespace

std::string ResourceResolver::stripQualifier(std::string name) {
  size_t pos = name.rfind("::");
  if (pos != std::string::npos) {
    return name.substr(pos + 2);
  }
  return name;
}

std::vector<std::string>
ResourceResolver::resourceList(const std::shared_ptr<DeclarationNode> &decl,
                               const std::string &propName) {
  std::vector<std::string> list;
  if (!decl) {
    return list;
  }
  auto prop = decl->getPropertyValue(propName);
  if (!prop || prop->getNodeType() == AST::None) {
    return list;
  }
  auto addItem = [&](const ASTNode &item) {
    if (!item || item->getNodeType() == AST::None) {
      return;
    }
    std::string name;
    if (auto origin = item->getCompilerProperty("resolvedFrom");
        origin && origin->getNodeType() == AST::Declaration) {
      // A constant replaced by its value (a resourceConfiguration in a
      // resource's configuration list)
      name = std::static_pointer_cast<DeclarationNode>(origin)->getName();
    } else if (item->getNodeType() == AST::String) {
      name = std::static_pointer_cast<ValueNode>(item)->getStringValue();
    } else {
      name = ASTQuery::getNodeName(item);
    }
    name = stripQualifier(name);
    if (!name.empty() && name != "none" &&
        std::find(list.begin(), list.end(), name) == list.end()) {
      list.push_back(name);
    }
  };
  if (prop->getNodeType() == AST::List) {
    for (const auto &child : prop->getChildren()) {
      addItem(child);
    }
  } else {
    addItem(prop);
  }
  return list;
}

bool ResourceResolver::isIsolatedDomain(
    const std::shared_ptr<DeclarationNode> &domDecl) {
  if (!domDecl) {
    return false;
  }
  auto execProp = domDecl->getPropertyValue("execution");
  if (!execProp || execProp->getNodeType() == AST::None) {
    return false;
  }
  if (auto origin = execProp->getCompilerProperty("resolvedFrom")) {
    if (origin->getNodeType() == AST::Declaration) {
      std::string name =
          std::static_pointer_cast<DeclarationNode>(origin)->getName();
      if (name == "ExecutionInterrupt" || name == "ExecutionHardware" ||
          name == "ExecutionThread") {
        return true;
      }
    }
  }
  if (execProp->getNodeType() == AST::Int) {
    int64_t val = std::static_pointer_cast<ValueNode>(execProp)->getIntValue();
    return val == 1 || val == 2 || val == 4;
  }
  std::string mode = stripQualifier(ASTQuery::getNodeName(execProp));
  return mode == "ExecutionInterrupt" || mode == "ExecutionHardware" ||
         mode == "ExecutionThread";
}

std::string
ResourcePlan::streamDomain(const std::shared_ptr<StreamNode> &stream,
                           const ASTNode &tree) const {
  using RR = ResourceResolver;
  std::string d = RR::stripQualifier(streamTargetDomain(stream, tree));
  if (!d.empty() && domains.count(d)) {
    return d;
  }
  std::string found;
  std::function<void(const ASTNode &)> scan = [&](const ASTNode &n) {
    if (!n || !found.empty()) {
      return;
    }
    if (n->getNodeType() == AST::Stream) {
      auto s = std::static_pointer_cast<StreamNode>(n);
      scan(s->getRight());
      scan(s->getLeft());
      return;
    }
    if (n->getNodeType() == AST::Function) {
      auto fn = std::static_pointer_cast<FunctionNode>(n);
      if (auto domProp = CodeAnalysis::suspendedDomain(
              fn, ASTQuery::findDeclarationForNode(fn, {}, tree))) {
        std::string cand = RR::stripQualifier(ASTQuery::getNodeName(domProp));
        if (domains.count(cand)) {
          found = cand;
          return;
        }
      }
    }
    std::string cand =
        RR::stripQualifier(CodeAnalysis::getNodeDomainName(n, {}, tree));
    if (!cand.empty() && domains.count(cand)) {
      found = cand;
    }
  };
  scan(stream);
  if (!found.empty()) {
    return found;
  }
  const std::string rootDomain = ASTQuery::getRootDomainName(tree);
  if (domains.count(rootDomain)) {
    return rootDomain;
  }
  if (domains.size() == 1) {
    return domains.begin()->first;
  }
  return {};
}

ResourcePlan ResourceResolver::resolve(ASTNode tree) {
  ResourcePlan plan;
  if (!tree) {
    return plan;
  }
  auto &allDomains = plan.domains;
  auto &allResources = plan.resources;

  // Native dependencies and configurations are found by name wherever they
  // are declared
  std::map<std::string, std::shared_ptr<DeclarationNode>> nativeDecls;
  std::map<std::string, std::shared_ptr<DeclarationNode>> configDecls;
  std::vector<std::shared_ptr<DeclarationNode>> settingsDecls;
  std::vector<std::shared_ptr<DeclarationNode>> testDecls;

  for (const auto &node : tree->getChildren()) {
    if (node->getNodeType() != AST::Declaration &&
        node->getNodeType() != AST::ArrayDeclaration) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    const std::string &et = decl->getEntityType();
    if (ASTQuery::isDomain(decl)) {
      if (!allDomains.count(decl->getName())) {
        plan.domainOrder.push_back(decl->getName());
      }
      allDomains[decl->getName()] = decl;
    } else if (et == "resource" || et == "domainResource") {
      allResources[decl->getName()] = decl;
    } else if (et == "device") {
      plan.devices.push_back(decl);
    } else if (et == "gpioPin") {
      plan.gpioPins.push_back(decl);
    } else if (et == "nativeDependency") {
      nativeDecls[decl->getName()] = decl;
    } else if (isSettingType(et)) {
      configDecls[decl->getName()] = decl;
    } else if (auto original = decl->getCompilerProperty("resourceConfiguration");
               original && original->getNodeType() == AST::Declaration) {
      // A resourceConfiguration the system turned into a constant
      configDecls[decl->getName()] =
          std::static_pointer_cast<DeclarationNode>(original);
    } else if (et == "domainSettings") {
      settingsDecls.push_back(decl);
    } else if (et == "functionTest") {
      testDecls.push_back(decl);
    } else {
      auto periphProp = decl->getPropertyValue("peripheral");
      if (periphProp && periphProp->getNodeType() == AST::String) {
        plan.pinFunctionPeripherals[decl->getName()] =
            std::static_pointer_cast<ValueNode>(periphProp)->getStringValue();
      }
    }
  }

  if (allDomains.empty()) {
    return plan;
  }

  // Active domains: user domains, domains with lifecycle streams, state
  // machines or subdomains, and the domains streams and blocks run in
  auto &activeDomainSet = plan.activeDomainSet;
  for (const auto &domName : plan.domainOrder) {
    auto domDecl = allDomains[domName];
    if (!domDecl->getCompilerProperty("framework")) {
      activeDomainSet.insert(domName);
    }
    for (const char *propName :
         {"onLoad", "onInit", "onReset", "onStop", "stateMachines",
          "preSubdomains", "postSubdomains"}) {
      auto p = domDecl->getPropertyValue(propName);
      if (p && p->getNodeType() == AST::List && !p->getChildren().empty()) {
        activeDomainSet.insert(domName);
      }
    }
  }
  for (const auto &node : tree->getChildren()) {
    if (node->getNodeType() == AST::Stream) {
      std::string d =
          plan.streamDomain(std::static_pointer_cast<StreamNode>(node), tree);
      if (!d.empty()) {
        activeDomainSet.insert(d);
      }
    } else if (node->getNodeType() == AST::Declaration ||
               node->getNodeType() == AST::ArrayDeclaration) {
      auto decl = std::static_pointer_cast<DeclarationNode>(node);
      // A domainSettings, a test or a setting's value names a domain or a
      // setting without running anything
      if (!ASTQuery::isDomain(decl) &&
          decl->getEntityType() != "domainSettings" &&
          decl->getEntityType() != "functionTest" &&
          !isOptionType(decl->getEntityType()) &&
          !decl->getCompilerProperty("framework")) {
        std::string d =
            stripQualifier(CodeAnalysis::getNodeDomainName(decl, {}, tree));
        if (!d.empty() && allDomains.count(d)) {
          activeDomainSet.insert(d);
        }
      }
    }
  }
  if (const std::string rootDomain = ASTQuery::getRootDomainName(tree);
      activeDomainSet.empty() && allDomains.count(rootDomain)) {
    activeDomainSet.insert(rootDomain);
  }
  // Activity reaches parentDomain, preSubdomains and postSubdomains
  {
    std::vector<std::string> work(activeDomainSet.begin(),
                                  activeDomainSet.end());
    while (!work.empty()) {
      std::string curr = work.back();
      work.pop_back();
      auto it = allDomains.find(curr);
      if (it == allDomains.end() || !it->second) {
        continue;
      }
      auto domDecl = it->second;
      if (auto parentProp = domDecl->getPropertyValue("parentDomain")) {
        if (parentProp->getNodeType() != AST::None) {
          std::string pName = stripQualifier(ASTQuery::getNodeName(parentProp));
          if (allDomains.count(pName) && activeDomainSet.insert(pName).second) {
            work.push_back(pName);
          }
        }
      }
      for (const char *subProp : {"preSubdomains", "postSubdomains"}) {
        for (const auto &subName : resourceList(domDecl, subProp)) {
          if (allDomains.count(subName) &&
              activeDomainSet.insert(subName).second) {
            work.push_back(subName);
          }
        }
      }
    }
  }
  for (const auto &domName : plan.domainOrder) {
    if (activeDomainSet.count(domName)) {
      plan.activeDomains.push_back(domName);
    }
  }

  // The resources each active domain holds, and who claims each resource
  for (const auto &domName : plan.activeDomains) {
    auto domDecl = allDomains[domName];
    std::set<std::string> providedDomRes;
    {
      std::set<std::string> visitedAnc;
      auto curr = domDecl;
      while (curr && visitedAnc.insert(curr->getName()).second) {
        for (const auto &pr : resourceList(curr, "providesResources")) {
          providedDomRes.insert(pr);
        }
        auto pProp = curr->getPropertyValue("parentDomain");
        if (!pProp || pProp->getNodeType() == AST::None) {
          break;
        }
        std::string pName = stripQualifier(ASTQuery::getNodeName(pProp));
        curr = allDomains.count(pName) ? allDomains[pName] : nullptr;
      }
    }

    auto directReq = resourceList(domDecl, "requiresResources");
    auto directProv = resourceList(domDecl, "providesResources");

    for (const auto &r : directReq) {
      plan.resourceClaims[r].push_back({domName, domDecl});
    }

    std::set<std::string> &eff = plan.effectiveResources[domName];
    std::vector<std::string> queue;
    auto addEff = [&](const std::string &r) {
      if (!r.empty() && eff.insert(r).second) {
        queue.push_back(r);
      }
    };

    for (const auto &r : directReq) {
      addEff(r);
    }
    for (const auto &r : directProv) {
      addEff(r);
    }
    for (const auto &r : providedDomRes) {
      addEff(r);
    }

    // Cooperative/inline subdomains without explicit requiresResources
    // inherit from their cooperative/inline parentDomain chain.
    if (directReq.empty() && !isIsolatedDomain(domDecl)) {
      std::set<std::string> visitedAnc;
      auto curr = domDecl;
      while (curr && visitedAnc.insert(curr->getName()).second) {
        auto pProp = curr->getPropertyValue("parentDomain");
        if (!pProp || pProp->getNodeType() == AST::None) {
          break;
        }
        std::string pName = stripQualifier(ASTQuery::getNodeName(pProp));
        auto parentDecl = allDomains.count(pName) ? allDomains[pName] : nullptr;
        if (!parentDecl || isIsolatedDomain(parentDecl)) {
          break;
        }
        auto pReq = resourceList(parentDecl, "requiresResources");
        if (!pReq.empty()) {
          for (const auto &r : pReq) {
            addEff(r);
          }
          break;
        }
        curr = parentDecl;
      }
    }

    while (!queue.empty()) {
      std::string r = queue.back();
      queue.pop_back();
      auto resIt = allResources.find(r);
      if (resIt == allResources.end() || !resIt->second) {
        continue;
      }
      auto resDecl = resIt->second;
      for (const auto &dep : resourceList(resDecl, "dependsOn")) {
        auto depIt = allResources.find(dep);
        if (depIt != allResources.end() && depIt->second &&
            depIt->second->getEntityType() == "domainResource") {
          if (!providedDomRes.count(dep) &&
              std::find(directReq.begin(), directReq.end(), dep) ==
                  directReq.end()) {
            plan.missingDomainResources.push_back({domDecl, {r, dep, domName}});
          }
        }
        addEff(dep);
      }
    }
  }

  // What the active domains bring into a build
  for (const auto &domName : plan.activeDomains) {
    auto domDecl = allDomains[domName];
    if (auto driver = domDecl->getPropertyValue("driver");
        driver && driver->getNodeType() == AST::String) {
      std::string name =
          std::static_pointer_cast<ValueNode>(driver)->getStringValue();
      if (!name.empty()) {
        plan.drivers[domName] = name;
      }
    }
    for (const auto &r : plan.effectiveResources[domName]) {
      plan.activeResources.insert(r);
    }
  }
  std::set<std::string> seenNative;
  for (const auto &r : plan.activeResources) {
    auto resIt = allResources.find(r);
    if (resIt == allResources.end() || !resIt->second) {
      continue;
    }
    for (const auto &native : resourceList(resIt->second, "native")) {
      auto nIt = nativeDecls.find(native);
      if (nIt != nativeDecls.end() && seenNative.insert(native).second) {
        plan.nativeDependencies.push_back(nIt->second);
      }
    }
    if (auto sources = resIt->second->getPropertyValue("runtimeSources");
        sources && sources->getNodeType() == AST::List) {
      for (const auto &src : sources->getChildren()) {
        if (src->getNodeType() != AST::String) {
          continue;
        }
        std::string path =
            std::static_pointer_cast<ValueNode>(src)->getStringValue();
        if (std::find(plan.runtimeSources.begin(), plan.runtimeSources.end(),
                      path) == plan.runtimeSources.end()) {
          plan.runtimeSources.push_back(path);
        }
      }
    }
  }

  // Each active domain's settings, and those DomainConfigure can change
  for (const auto &domName : plan.activeDomains) {
    auto &settings = plan.runtimeSettings[domName];
    auto &allSettings = plan.domainSettings[domName];
    std::set<std::string> seen;
    // Resources in the order the domain names them, then the rest
    std::vector<std::string> ordered =
        resourceList(allDomains[domName], "requiresResources");
    for (const auto &r : plan.effectiveResources[domName]) {
      if (std::find(ordered.begin(), ordered.end(), r) == ordered.end()) {
        ordered.push_back(r);
      }
    }
    for (const auto &r : ordered) {
      auto resIt = allResources.find(r);
      if (resIt == allResources.end() || !resIt->second) {
        continue;
      }
      for (const auto &configName :
           resourceList(resIt->second, "configuration")) {
        auto cIt = configDecls.find(configName);
        if (cIt == configDecls.end() || !seen.insert(configName).second) {
          continue;
        }
        const auto &config = cIt->second;
        allSettings.push_back(configName);
        auto runtime = config->getPropertyValue("runtime");
        if (!runtime || runtime->getNodeType() != AST::Switch ||
            !std::static_pointer_cast<ValueNode>(runtime)->getSwitchValue()) {
          continue;
        }
        ResourcePlan::RuntimeSetting setting;
        setting.name = configName;
        setting.resource = r;
        setting.label = stringProperty(config, "name");
        setting.defaultValue = numberProperty(config, "default");
        setting.value = setting.defaultValue;
        setting.minimum = numberProperty(config, "minimum");
        setting.maximum = numberProperty(config, "maximum");
        if (auto values = config->getPropertyValue("possibleValues");
            values && values->getNodeType() == AST::List) {
          for (const auto &v : values->getChildren()) {
            if (v->getNodeType() == AST::Int || v->getNodeType() == AST::Real) {
              setting.possibleValues.push_back(
                  std::static_pointer_cast<ValueNode>(v)->toReal());
            }
          }
        }
        settings.push_back(setting);
      }
    }
  }
  plan.settingDecls = configDecls;

  // Every functionTest's settings: those of its target and of the resources
  // it requires. They change nothing the domains start with
  std::map<std::string, std::shared_ptr<DeclarationNode>> testsByName;
  for (const auto &test : testDecls) {
    testsByName[test->getName()] = test;
    ResourcePlan::TestSettings entry;
    if (auto target = test->getPropertyValue("target");
        target && target->getNodeType() != AST::None) {
      entry.domain = stripQualifier(ASTQuery::getNodeName(target));
    }
    auto addSetting = [&](const std::string &name) {
      if (std::find(entry.settings.begin(), entry.settings.end(), name) ==
          entry.settings.end()) {
        entry.settings.push_back(name);
      }
    };
    // The target's settings, then those of the domains it runs inside
    std::set<std::string> visited;
    for (std::string domain = entry.domain;
         !domain.empty() && visited.insert(domain).second;) {
      auto settingsIt = plan.domainSettings.find(domain);
      if (settingsIt != plan.domainSettings.end()) {
        for (const auto &name : settingsIt->second) {
          addSetting(name);
        }
      }
      auto domIt = allDomains.find(domain);
      if (domIt == allDomains.end() || !domIt->second) {
        break;
      }
      auto parent = domIt->second->getPropertyValue("parentDomain");
      domain = parent && parent->getNodeType() != AST::None
                   ? stripQualifier(ASTQuery::getNodeName(parent))
                   : std::string();
    }
    // The resources the test requires
    if (auto list = test->getPropertyValue("requiresResources");
        list && list->getNodeType() == AST::List) {
      for (const auto &item : list->getChildren()) {
        if (!item || item->getNodeType() == AST::None) {
          continue;
        }
        std::string name =
            item->getNodeType() == AST::String
                ? std::static_pointer_cast<ValueNode>(item)->getStringValue()
                : ASTQuery::getNodeName(item);
        name = stripQualifier(name);
        entry.resources.emplace_back(name, item);
        auto resIt = allResources.find(name);
        if (resIt == allResources.end() || !resIt->second) {
          continue;
        }
        for (const auto &configName :
             resourceList(resIt->second, "configuration")) {
          if (configDecls.count(configName)) {
            addSetting(configName);
          }
        }
      }
    }
    plan.testSettings[test->getName()] = std::move(entry);
  }

  // The values domainSettings give. CodeValidator::findResourceErrors checks
  // them; here a runtime setting of a domain takes its value, and a test
  // records the values it runs its target with
  for (const auto &decl : settingsDecls) {
    std::string domain;
    if (auto domainProp = decl->getPropertyValue("domain")) {
      domain = domainProp->getNodeType() == AST::String
                   ? std::static_pointer_cast<ValueNode>(domainProp)
                         ->getStringValue()
                   : ASTQuery::getNodeName(domainProp);
      domain = stripQualifier(domain);
    }
    ResourcePlan::TestSettings *test = nullptr;
    std::string testName;
    if (testsByName.count(domain)) {
      testName = domain;
      test = &plan.testSettings[testName];
      domain = test->domain;
    }
    for (auto entry : optionItems(decl, tree)) {
      entry.domain = domain;
      entry.test = testName;
      plan.settingValues.push_back(entry);
      if (entry.name.empty()) {
        continue;
      }
      // The value it gives, when it is one CodeValidator accepts the form of
      double value = 0;
      if (entry.kind == "configurationFlag") {
        value = 1.0;
      } else if (entry.value && entry.value->getNodeType() == AST::Switch) {
        value = std::static_pointer_cast<ValueNode>(entry.value)
                        ->getSwitchValue()
                    ? 1.0
                    : 0.0;
      } else if (entry.value && (entry.value->getNodeType() == AST::Int ||
                                 entry.value->getNodeType() == AST::Real)) {
        value = std::static_pointer_cast<ValueNode>(entry.value)->toReal();
      } else {
        continue;
      }
      if (test) {
        test->values.emplace_back(entry.name, value);
        continue;
      }
      auto it = plan.runtimeSettings.find(domain);
      if (it == plan.runtimeSettings.end()) {
        continue;
      }
      for (auto &setting : it->second) {
        if (setting.name == entry.name) {
          setting.value = value;
          setting.given = true;
        }
      }
    }
  }
  return plan;
}

bool ResourceResolver::isSettingType(const std::string &entityType) {
  return entityType == "resourceConfiguration" || entityType == "platformFlag";
}

bool ResourceResolver::isOptionType(const std::string &entityType) {
  return entityType == "configurationOption" ||
         entityType == "configurationFlag" ||
         entityType == "configurationSwitch" ||
         entityType == "configurationValue";
}

std::vector<ResourcePlan::SettingValue> ResourceResolver::optionItems(
    const std::shared_ptr<DeclarationNode> &settings, const ASTNode &tree) {
  std::vector<ResourcePlan::SettingValue> items;
  auto list = settings ? settings->getPropertyValue("options") : nullptr;
  if (!list || list->getNodeType() != AST::List) {
    return items;
  }
  // A top-level declaration by name
  auto findDecl = [&](const std::string &name)
      -> std::shared_ptr<DeclarationNode> {
    if (!tree) {
      return nullptr;
    }
    for (const auto &node : tree->getChildren()) {
      if (node && node->getNodeType() == AST::Declaration &&
          std::static_pointer_cast<DeclarationNode>(node)->getName() == name) {
        return std::static_pointer_cast<DeclarationNode>(node);
      }
    }
    return nullptr;
  };
  // The setting a name or a node stands for: a resourceConfiguration, or the
  // constant the system made of one
  auto settingOf = [&](const ASTNode &node) -> std::string {
    if (!node) {
      return {};
    }
    if (auto origin = node->getCompilerProperty("resolvedFrom");
        origin && origin->getNodeType() == AST::Declaration) {
      auto decl = std::static_pointer_cast<DeclarationNode>(origin);
      if (isSettingType(decl->getEntityType()) ||
          decl->getCompilerProperty("resourceConfiguration")) {
        return decl->getName();
      }
      return {};
    }
    std::string name =
        node->getNodeType() == AST::String
            ? std::static_pointer_cast<ValueNode>(node)->getStringValue()
            : node->getNodeType() == AST::Entity ? ASTQuery::getNodeName(node)
                                                 : std::string();
    name = stripQualifier(name);
    auto decl = findDecl(name);
    if (decl && (isSettingType(decl->getEntityType()) ||
                 decl->getCompilerProperty("resourceConfiguration"))) {
      return name;
    }
    return {};
  };
  auto writtenOf = [](const ASTNode &node) -> std::string {
    if (!node) {
      return {};
    }
    if (auto origin = node->getCompilerProperty("resolvedFrom");
        origin && origin->getNodeType() == AST::Declaration) {
      return std::static_pointer_cast<DeclarationNode>(origin)->getName();
    }
    if (node->getNodeType() == AST::String) {
      return std::static_pointer_cast<ValueNode>(node)->getStringValue();
    }
    return ASTQuery::getNodeName(node);
  };
  for (const auto &item : list->getChildren()) {
    if (!item || item->getNodeType() == AST::None) {
      continue;
    }
    ResourcePlan::SettingValue entry;
    entry.where = item;
    entry.at = settings;
    // An option written in place, or named
    std::shared_ptr<DeclarationNode> option;
    if (item->getNodeType() == AST::Declaration) {
      option = std::static_pointer_cast<DeclarationNode>(item);
    } else if (item->getNodeType() == AST::Entity) {
      auto decl = findDecl(stripQualifier(ASTQuery::getNodeName(item)));
      if (decl && isOptionType(decl->getEntityType())) {
        option = decl;
      }
    }
    if (option && isOptionType(option->getEntityType())) {
      auto named = option->getPropertyValue("option");
      entry.kind = option->getEntityType();
      entry.name = settingOf(named);
      entry.written = writtenOf(named);
      entry.value = option->getPropertyValue("value");
      if (entry.value && entry.value->getNodeType() == AST::None) {
        entry.value = nullptr;
      }
    } else {
      entry.name = settingOf(item);
      entry.written = writtenOf(item);
    }
    items.push_back(entry);
  }
  return items;
}

std::vector<ResourcePlan::NativeDependency> ResourcePlan::natives() const {
  using RR = ResourceResolver;
  std::vector<NativeDependency> result;
  for (const auto &decl : nativeDependencies) {
    NativeDependency native;
    native.name = decl->getName();
    native.packageVersion = RR::stringProperty(decl, "packageVersion");
    native.url = RR::stringProperty(decl, "url");
    native.sha256 = RR::stringProperty(decl, "sha256");
    native.cmakeTarget = RR::stringProperty(decl, "cmakeTarget");
    native.license = RR::stringProperty(decl, "license");
    native.homepage = RR::stringProperty(decl, "homepage");
    if (auto options = decl->getPropertyValue("cmakeOptions");
        options && options->getNodeType() == AST::List) {
      for (const auto &option : options->getChildren()) {
        if (option->getNodeType() == AST::String) {
          native.cmakeOptions.push_back(
              std::static_pointer_cast<ValueNode>(option)->getStringValue());
        }
      }
    }
    result.push_back(native);
  }
  return result;
}

std::string
ResourceResolver::stringProperty(const std::shared_ptr<DeclarationNode> &decl,
                                 const std::string &propName) {
  auto value = decl ? decl->getPropertyValue(propName) : nullptr;
  if (value && value->getNodeType() == AST::String) {
    return std::static_pointer_cast<ValueNode>(value)->getStringValue();
  }
  return {};
}

double
ResourceResolver::numberProperty(const std::shared_ptr<DeclarationNode> &decl,
                                 const std::string &propName) {
  auto value = decl ? decl->getPropertyValue(propName) : nullptr;
  if (value &&
      (value->getNodeType() == AST::Int || value->getNodeType() == AST::Real)) {
    return std::static_pointer_cast<ValueNode>(value)->toReal();
  }
  if (value && value->getNodeType() == AST::Switch) {
    return std::static_pointer_cast<ValueNode>(value)->getSwitchValue() ? 1.0
                                                                        : 0.0;
  }
  return std::numeric_limits<double>::quiet_NaN();
}

bool ResourceResolver::isSwitchSetting(
    const std::shared_ptr<DeclarationNode> &config) {
  auto type = config ? config->getPropertyValue("type") : nullptr;
  return type && stripQualifier(ASTQuery::getNodeName(type)) == "Switch";
}
