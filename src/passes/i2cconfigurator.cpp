/*
    Stride is licensed under the terms of the GNU Affero General Public License
   version 3.

    Copyright (C) 2022-2026 Andres Cabrera
    All rights reserved.
*/

#include "i2cconfigurator.hpp"

#include "stride/parser/declarationnode.h"
#include "stride/parser/entitynode.h"
#include "stride/parser/functionnode.h"
#include "stride/parser/listnode.h"
#include "stride/parser/propertynode.h"
#include "stride/parser/streamnode.h"
#include "stride/parser/valuenode.h"
#include "stride/stridegen/codeanalysis.hpp"
#include "stride/utils/astquery.h"

#include <functional>
#include <map>
#include <set>

using namespace strd;

namespace {

bool isI2cCoreModuleCall(const std::shared_ptr<FunctionNode> &func) {
  const auto &name = func->getName();
  if (name != "Write" && name != "Read" && name != "WriteReg" &&
      name != "ReadReg" && name != "ReadReg16") {
    return false;
  }
  auto ns = func->getNamespaceList();
  return !ns.empty() && ns.back() == "I2c";
}

// Whether a module takes an i2cDevice: it declares one as the entity of its
// `device` port, as the I2c modules and the chip drivers do. A `device`
// property of any other module is that module's own business.
bool takesI2cDevice(const std::shared_ptr<DeclarationNode> &module) {
  auto entities = module ? module->getPropertyValue("entities") : nullptr;
  if (!entities || entities->getNodeType() != AST::List) {
    return false;
  }
  for (const auto &item : entities->getChildren()) {
    if (item && item->getNodeType() == AST::Declaration &&
        std::static_pointer_cast<DeclarationNode>(item)->getEntityType() ==
            "i2cDevice") {
      return true;
    }
  }
  return false;
}

std::string stripNamespace(const std::string &name) {
  auto sep = name.rfind("::");
  return sep == std::string::npos ? name : name.substr(sep + 2);
}

std::string chipPinKey(const BoardPin &pin) {
  if (!pin.port.empty() && pin.bit >= 0) {
    return pin.port + ":" + std::to_string(pin.bit);
  }
  if (!pin.package.empty()) {
    return "pkg:" + pin.package;
  }
  return pin.label;
}

} // namespace

void I2cConfigurator::processI2c() {
  if (!m_ctx.system) {
    return;
  }

  // Collect top-level i2cDevice and gpioPin declarations from the program and
  // imported rig files.
  std::vector<std::shared_ptr<DeclarationNode>> deviceDecls;
  std::vector<std::shared_ptr<DeclarationNode>> pinDecls;
  std::set<const void *> seen;
  auto collectDecl = [&](const ASTNode &node) {
    if (!node || node->getNodeType() != AST::Declaration) {
      return;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    if (!seen.insert(decl.get()).second) {
      return;
    }
    if (decl->getEntityType() == "i2cDevice") {
      deviceDecls.push_back(decl);
    } else if (decl->getEntityType() == "gpioPin") {
      pinDecls.push_back(decl);
    }
  };
  for (const auto &child : m_ctx.tree->getChildren()) {
    collectDecl(child);
  }
  for (const auto &objects : m_ctx.system->getImportTrees()) {
    for (const auto &node : objects.second) {
      collectDecl(node);
    }
  }

  // Collect module declarations from both the program and imported files so
  // driver/rig wrapper modules (e.g. I2cRig::ReadTemperature calling
  // Mpu6050::Temperature(device: Imu)) can be lowered when called.
  std::map<std::string, std::vector<std::shared_ptr<DeclarationNode>>>
      modulesByName;
  auto collectModuleDecl = [&](const ASTNode &node) {
    if (!node || node->getNodeType() != AST::Declaration) {
      return;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    if (decl->getEntityType() == "module") {
      modulesByName[decl->getName()].push_back(decl);
    }
  };
  for (const auto &child : m_ctx.tree->getChildren()) {
    collectModuleDecl(child);
  }
  for (const auto &objects : m_ctx.system->getImportTrees()) {
    for (const auto &node : objects.second) {
      collectModuleDecl(node);
    }
  }

  // The modules that take an i2cDevice, found before lowering turns those
  // entities into signals
  std::set<std::string> i2cModules;
  for (const auto &[name, modules] : modulesByName) {
    for (const auto &module : modules) {
      if (takesI2cDevice(module)) {
        i2cModules.insert(name);
      }
    }
  }
  // Any call to an I2c::* module, or to a driver module that takes an
  // i2cDevice (e.g. Mpu6050::Temperature(device: Imu))
  auto isI2cDeviceCall = [&](const std::shared_ptr<FunctionNode> &func) {
    return isI2cCoreModuleCall(func) ||
           (func->getPropertyValue("device") &&
            i2cModules.count(func->getName()));
  };

  // Find all top-level streams in the program, plus streams inside modules
  // reachable from them, paired with the caller's stream for domain lookup.
  struct StreamWork {
    std::shared_ptr<StreamNode> stream;
    std::shared_ptr<StreamNode> domainAnchor;
  };
  std::vector<StreamWork> streams;
  std::set<const void *> visitedModules;

  std::function<void(const ASTNode &, const std::shared_ptr<StreamNode> &)>
      collectStreams = [&](const ASTNode &node,
                           const std::shared_ptr<StreamNode> &anchor) {
        if (!node) {
          return;
        }
        if (node->getNodeType() == AST::Stream) {
          auto st = std::static_pointer_cast<StreamNode>(node);
          auto effAnchor = anchor ? anchor : st;
          streams.push_back({st, effAnchor});
          std::function<void(const ASTNode &)> followCalls =
              [&](const ASTNode &n) {
                if (!n) {
                  return;
                }
                if (n->getNodeType() == AST::Stream) {
                  auto s = std::static_pointer_cast<StreamNode>(n);
                  followCalls(s->getLeft());
                  followCalls(s->getRight());
                  return;
                }
                if (n->getNodeType() == AST::Function) {
                  auto fn = std::static_pointer_cast<FunctionNode>(n);
                  auto it = modulesByName.find(fn->getName());
                  if (it != modulesByName.end()) {
                    for (const auto &modDecl : it->second) {
                      if (visitedModules.insert(modDecl.get()).second) {
                        collectStreams(modDecl, effAnchor);
                      }
                    }
                  }
                }
              };
          followCalls(st);
          return;
        }
        if (node->getNodeType() == AST::Declaration) {
          for (const auto &prop :
               std::static_pointer_cast<DeclarationNode>(node)
                   ->getProperties()) {
            if (prop && prop->getValue() &&
                prop->getValue()->getNodeType() == AST::List) {
              for (const auto &item : prop->getValue()->getChildren()) {
                if (item && item->getNodeType() == AST::Stream) {
                  collectStreams(item, anchor);
                }
              }
            }
          }
        }
      };
  for (const auto &child : m_ctx.tree->getChildren()) {
    collectStreams(child, nullptr);
  }

  bool usesI2cModules = false;
  ASTNode firstI2cCall;
  std::function<void(const ASTNode &)> scanCalls = [&](const ASTNode &node) {
    if (!node || usesI2cModules) {
      return;
    }
    if (node->getNodeType() == AST::Function &&
        isI2cDeviceCall(std::static_pointer_cast<FunctionNode>(node))) {
      usesI2cModules = true;
      firstI2cCall = node;
      return;
    }
    if (node->getNodeType() == AST::Stream) {
      auto s = std::static_pointer_cast<StreamNode>(node);
      scanCalls(s->getLeft());
      scanCalls(s->getRight());
    }
  };
  for (const auto &w : streams) {
    scanCalls(w.stream);
  }

  if (deviceDecls.empty() && !usesI2cModules) {
    return;
  }

  auto addError = [&](const std::string &file, int line,
                      const std::string &message) {
    m_ctx.addError(LangError::InvalidHardware, file, line, {message});
  };

  auto systems = ASTQuery::getSystemNodes(m_ctx.tree);
  if (systems.empty() || systems.front()->hwPlatforms().empty()) {
    const ASTNode where =
        deviceDecls.empty() ? firstI2cCall : ASTNode(deviceDecls.front());
    addError(where ? where->getFilename() : m_ctx.tree->getFilename(),
             where ? where->getLine() : 0,
             "i2cDevice and the I2c modules need a board: use <Platform> "
             "version 1.0 on <Board>");
    return;
  }

  auto systemNode = systems.front();
  const auto &hardware = m_platformInit.ensureHardwareResolved();
  if (!hardware) {
    addError(systemNode->getFilename(), systemNode->getLine(),
             m_ctx.hardwareResolveError);
    return;
  }

  std::vector<I2cDeviceConfig> extraDevices;
  extraDevices.reserve(deviceDecls.size());
  for (const auto &decl : deviceDecls) {
    extraDevices.push_back(I2cDeviceConfig::fromDeclaration(decl));
  }

  // Structural validation of declared i2cPorts & i2cDevices (without
  // reserving unreferenced board ports against gpioPins).
  for (const auto &err : HardwareResolver::checkI2c(*hardware, extraDevices)) {
    m_ctx.addError(LangError::InvalidHardware, err.file, err.line,
                   {err.message},
                   err.warning ? LangError::Warning : LangError::Error);
  }
  if (m_ctx.hasErrors()) {
    return;
  }

  // Build deterministic port index map (busId = index in hardware->i2cPorts()).
  const auto ports = hardware->i2cPorts();
  std::map<std::string, int64_t> portBusId;
  std::map<std::string, I2cPortConfig> portByName;
  for (size_t i = 0; i < ports.size(); ++i) {
    portBusId[ports[i].name] = static_cast<int64_t>(i);
    portByName[ports[i].name] = ports[i];
  }

  // Build unified device lookup (board/rig busDevices + top-level rig
  // i2cDevices, with aliases resolved).
  auto boardDevices = hardware->i2cDevices();
  std::map<std::string, I2cDeviceConfig> deviceByName;
  for (const auto &d : boardDevices) {
    deviceByName[d.name] = d;
  }
  for (auto dev : extraDevices) {
    if (!dev.aliases.empty()) {
      auto it = deviceByName.find(dev.aliases);
      if (it != deviceByName.end()) {
        if (dev.port.empty()) {
          dev.port = it->second.port;
        }
        if (!dev.address) {
          dev.address = it->second.address;
          dev.addressBits = it->second.addressBits;
        }
        if (!dev.maxSpeedHz) {
          dev.maxSpeedHz = it->second.maxSpeedHz;
        }
        if (dev.resetPin.empty()) {
          dev.resetPin = it->second.resetPin;
        }
        if (dev.irqPin.empty()) {
          dev.irqPin = it->second.irqPin;
        }
      }
    }
    deviceByName[dev.name] = dev;
  }

  // Helper to find the domain name of a stream.
  auto streamDomainName = [&](const std::shared_ptr<StreamNode> &s) {
    std::string domName;
    std::function<void(const ASTNode &)> findDom = [&](const ASTNode &n) {
      if (!n || !domName.empty()) {
        return;
      }
      if (n->getNodeType() == AST::Stream) {
        auto st = std::static_pointer_cast<StreamNode>(n);
        findDom(st->getRight());
        findDom(st->getLeft());
        return;
      }
      std::string d = CodeAnalysis::getNodeDomainName(n, {}, m_ctx.tree);
      d = stripNamespace(d);
      if (!d.empty()) {
        domName = d;
      }
    };
    findDom(s);
    return domName.empty() ? ASTQuery::getRootDomainName(m_ctx.tree) : domName;
  };

  auto isOneShot = [&](const std::string &name) {
    if (name == ASTQuery::getRootDomainName(m_ctx.tree)) {
      return true;
    }
    if (auto domain = ASTQuery::findDomainDeclaration(name, m_ctx.tree)) {
      return ASTQuery::isOneShotDomain(domain);
    }
    for (const auto &objects : m_ctx.system->getImportTrees()) {
      if (auto domain = ASTQuery::findDeclarationByName(
              name, {{nullptr, objects.second}}, nullptr, {})) {
        return ASTQuery::isOneShotDomain(domain);
      }
    }
    return false;
  };

  // Pack (busId, address) into a positive 15-bit descriptor handle so it fits
  // in both 16-bit Int (AVR) and 32-bit Int (ARM/Linux):
  //   bits 0..9  = I2C address (7-bit or 10-bit, 0..1023)
  //   bits 10..14 = busId (0..31)
  auto packHandle = [](int64_t busId, int64_t address) -> int64_t {
    return ((busId & 0x1F) << 10) | (address & 0x3FF);
  };

  // Lower module-local `i2cDevice Device {}` entities into `signal Device {
  // type: Int domain: <mainPort>.domain default: 0 }` so declarations mirror
  // calls (`device:`) while downstream passes see a standard scalar handle.
  auto lowerModuleI2cDeviceEntities =
      [&](const std::shared_ptr<DeclarationNode> &modDecl) {
        if (!modDecl) {
          return;
        }
        auto entitiesVal = modDecl->getPropertyValue("entities");
        if (!entitiesVal || entitiesVal->getNodeType() != AST::List) {
          return;
        }
        // Find the module's main port domain expression (e.g. OutputPort.domain
        // or InputPort.domain) by copying the domain property from any sibling
        // entity in the same module.
        ASTNode portDomainExpr;
        for (const auto &item : entitiesVal->getChildren()) {
          if (item && item->getNodeType() == AST::Declaration) {
            auto d = std::static_pointer_cast<DeclarationNode>(item);
            if (d->getEntityType() != "i2cDevice") {
              if (auto dom = d->getPropertyValue("domain")) {
                portDomainExpr = dom->deepCopy();
                break;
              }
            }
          }
        }
        for (const auto &item : entitiesVal->getChildren()) {
          if (!item || item->getNodeType() != AST::Declaration) {
            continue;
          }
          auto d = std::static_pointer_cast<DeclarationNode>(item);
          if (d->getEntityType() != "i2cDevice") {
            continue;
          }
          const std::string fname = d->getFilename();
          const char *file = fname.c_str();
          const int line = d->getLine();
          auto oldProps = d->getProperties();
          for (const auto &p : oldProps) {
            d->removeProperty(p);
          }
          d->setEntityType("signal");
          d->setPropertyValue(
              "type", std::make_shared<EntityNode>("Int", file, line));
          if (portDomainExpr) {
            d->setPropertyValue("domain", portDomainExpr->deepCopy());
          }
          d->setPropertyValue("default",
                              std::make_shared<ValueNode>(int64_t(0), file,
                                                          line));
        }
      };
  for (const auto &[name, mods] : modulesByName) {
    for (const auto &modDecl : mods) {
      lowerModuleI2cDeviceEntities(modDecl);
    }
  }

  // Rewrite `device: <i2cDevice>` (and `port: <i2cPort> address: <addr>`) into
  // `device: <packedHandle>`, track active ports/devices, and enforce
  // single-domain access per active bus.
  std::set<std::string> activePorts;
  std::set<std::string> activeDevices;
  std::map<std::string, std::string> portOwnerDomain;

  auto rewriteCall = [&](const std::shared_ptr<FunctionNode> &func,
                         const std::string &domainName) {
    auto devRef = func->getPropertyValue("device");
    auto portRef = func->getPropertyValue("port");
    auto addrRef = func->getPropertyValue("address");

    std::string resolvedPort;
    int64_t resolvedAddr = -1;

    if (devRef) {
      // Already lowered to an integer handle or forwarding a local `Device`
      // parameter inside a driver module.
      if (devRef->getNodeType() == AST::Int) {
        return;
      }
      std::string devName = stripNamespace(ASTQuery::getNodeName(devRef));
      auto it = deviceByName.find(devName);
      if (it == deviceByName.end()) {
        // Forwarding a module-local `i2cDevice` port (e.g. `device: Device`)
        // or a non-I2C module's `device:` property: leave untouched.
        return;
      }
      const auto &dev = it->second;
      if (dev.port.empty() || !dev.address) {
        addError(func->getFilename(), func->getLine(),
                 "i2cDevice '" + dev.name + "' is missing port or address");
        return;
      }
      resolvedPort = dev.port;
      resolvedAddr = *dev.address;
      activeDevices.insert(dev.name);
    } else if (portRef) {
      resolvedPort = stripNamespace(ASTQuery::getNodeName(portRef));
      if (!addrRef || addrRef->getNodeType() != AST::Int) {
        addError(func->getFilename(), func->getLine(),
                 "I2c::" + func->getName() +
                     " with port: also requires an integer address:");
        return;
      }
      resolvedAddr =
          std::static_pointer_cast<ValueNode>(addrRef)->getIntValue();
    } else {
      return;
    }

    auto busIt = portBusId.find(resolvedPort);
    if (busIt == portBusId.end()) {
      addError(func->getFilename(), func->getLine(),
               "I2c::" + func->getName() + " references unknown i2cPort '" +
                   resolvedPort + "'");
      return;
    }

    activePorts.insert(resolvedPort);

    // Enforce single-domain access per active bus across runtime domains.
    // A one-shot domain runs once at startup before any other domain, so
    // sensor initialization there cannot race with a runtime domain.
    if (!isOneShot(domainName)) {
      auto [domIt, inserted] = portOwnerDomain.emplace(resolvedPort, domainName);
      if (!inserted && domIt->second != domainName) {
        addError(func->getFilename(), func->getLine(),
                 "i2cPort '" + resolvedPort + "' is accessed from both '" +
                     domIt->second + "' and '" + domainName +
                     "'; concurrent multi-domain I2C access is not supported");
        return;
      }
    }

    // Keep the `device:` property name (mirroring the module's DevicePort) and
    // set its value to the packed descriptor handle (see packHandle).
    std::vector<ASTNode> kept;
    for (const auto &child : func->getChildren()) {
      if (child && child->getNodeType() == AST::Property) {
        const auto &pname =
            std::static_pointer_cast<PropertyNode>(child)->getName();
        if (pname == "device" || pname == "port" || pname == "address") {
          continue;
        }
      }
      kept.push_back(child);
    }
    func->setChildren(kept);
    const std::string fileName = func->getFilename();
    const char *file = fileName.c_str();
    const int line = func->getLine();
    const int64_t handle = packHandle(busIt->second, resolvedAddr);
    func->setPropertyValue("device",
                           std::make_shared<ValueNode>(handle, file, line));
  };

  for (const auto &w : streams) {
    const std::string dom = streamDomainName(w.domainAnchor);
    std::function<void(const ASTNode &)> walk = [&](const ASTNode &n) {
      if (!n) {
        return;
      }
      if (n->getNodeType() == AST::Stream) {
        auto st = std::static_pointer_cast<StreamNode>(n);
        walk(st->getLeft());
        walk(st->getRight());
        return;
      }
      if (n->getNodeType() == AST::Function) {
        auto fn = std::static_pointer_cast<FunctionNode>(n);
        if (isI2cDeviceCall(fn)) {
          rewriteCall(fn, dom);
        }
      }
    };
    walk(w.stream);
  }

  // Lower top-level rig `i2cDevice` declarations to `constant` handles so
  // downstream passes (fillDefaultProperties, codegen) never see raw
  // `i2cDevice` declarations.
  for (const auto &decl : deviceDecls) {
    int64_t handle = 0;
    if (auto it = deviceByName.find(decl->getName());
        it != deviceByName.end() && it->second.address) {
      if (auto busIt = portBusId.find(it->second.port);
          busIt != portBusId.end()) {
        handle = packHandle(busIt->second, *it->second.address);
      }
    }
    const std::string fname = decl->getFilename();
    const char *file = fname.c_str();
    const int line = decl->getLine();
    auto oldProps = decl->getProperties();
    for (const auto &p : oldProps) {
      decl->removeProperty(p);
    }
    decl->setEntityType("constant");
    decl->setPropertyValue("value",
                           std::make_shared<ValueNode>(handle, file, line));
  }

  // Cross-check active I2C port pins and active device sideband pins against
  // gpioPins (unreferenced board ports do not lock their pins).
  if (!activePorts.empty() && !pinDecls.empty()) {
    std::map<std::string, std::string> activeClaimedPins;
    for (const auto &portName : activePorts) {
      auto it = portByName.find(portName);
      if (it == portByName.end()) {
        continue;
      }
      for (const auto &[label, role] :
           {std::pair{it->second.sda, "sda"},
            std::pair{it->second.scl, "scl"}}) {
        if (auto bp = label.empty() ? std::nullopt : hardware->boardPin(label)) {
          activeClaimedPins[chipPinKey(*bp)] =
              "active i2cPort '" + portName + "' " + role;
        }
      }
    }
    for (const auto &devName : activeDevices) {
      auto it = deviceByName.find(devName);
      if (it == deviceByName.end()) {
        continue;
      }
      for (const auto &[label, role] :
           {std::pair{it->second.resetPin, "resetPin"},
            std::pair{it->second.irqPin, "irqPin"}}) {
        if (auto bp = label.empty() ? std::nullopt : hardware->boardPin(label)) {
          activeClaimedPins[chipPinKey(*bp)] =
              "active i2cDevice '" + devName + "' " + role;
        }
      }
    }
    for (const auto &pinDecl : pinDecls) {
      auto cfg = GpioPinConfig::fromDeclaration(pinDecl);
      auto bp = hardware->boardPin(cfg.label);
      if (!bp) {
        continue;
      }
      if (auto it = activeClaimedPins.find(chipPinKey(*bp));
          it != activeClaimedPins.end()) {
        addError(cfg.file, cfg.line,
                 "gpioPin " + cfg.name + " uses " + cfg.label +
                     ", which conflicts with " + it->second);
      }
    }
  }

  // Record active i2cPort names on the root tree for backend board-header
  // generation (lazy initialization of only used buses).
  if (!activePorts.empty()) {
    auto list = std::make_shared<ListNode>(m_ctx.tree->getFilename().c_str(), 0);
    for (const auto &portName : activePorts) {
      list->addChild(std::make_shared<ValueNode>(
          portName, m_ctx.tree->getFilename().c_str(), 0));
    }
    m_ctx.tree->setCompilerProperty("activeI2cPorts", list);
  }
}

void I2cConfigurator::lowerDeviceEntities() {
  std::set<const void *> visited;
  std::function<void(const ASTNode &)> walk = [&](const ASTNode &node) {
    if (!node || !visited.insert(node.get()).second) {
      return;
    }
    if (node->getNodeType() == AST::Declaration) {
      auto decl = std::static_pointer_cast<DeclarationNode>(node);
      if (decl->getEntityType() == "module") {
        auto entitiesVal = decl->getPropertyValue("entities");
        if (entitiesVal && entitiesVal->getNodeType() == AST::List) {
          ASTNode portDomainExpr;
          for (const auto &item : entitiesVal->getChildren()) {
            if (item && item->getNodeType() == AST::Declaration) {
              auto d = std::static_pointer_cast<DeclarationNode>(item);
              if (d->getEntityType() != "i2cDevice") {
                if (auto dom = d->getPropertyValue("domain")) {
                  portDomainExpr = dom->deepCopy();
                  break;
                }
              }
            }
          }
          for (const auto &item : entitiesVal->getChildren()) {
            if (!item || item->getNodeType() != AST::Declaration) {
              continue;
            }
            auto d = std::static_pointer_cast<DeclarationNode>(item);
            if (d->getEntityType() != "i2cDevice") {
              continue;
            }
            const std::string fname = d->getFilename();
            const char *file = fname.c_str();
            const int line = d->getLine();
            auto oldProps = d->getProperties();
            for (const auto &p : oldProps) {
              d->removeProperty(p);
            }
            d->setEntityType("signal");
            d->setPropertyValue(
                "type", std::make_shared<EntityNode>("Int", file, line));
            if (portDomainExpr) {
              d->setPropertyValue("domain", portDomainExpr->deepCopy());
            }
            d->setPropertyValue(
                "default", std::make_shared<ValueNode>(int64_t(0), file, line));
          }
        }
        return;
      }
      for (const auto &prop : decl->getProperties()) {
        if (prop) {
          walk(prop->getValue());
        }
      }
    }
    for (const auto &child : node->getChildren()) {
      walk(child);
    }
  };
  if (m_ctx.tree) {
    walk(m_ctx.tree);
  }
  if (m_ctx.system) {
    for (const auto &objects : m_ctx.system->getImportTrees()) {
      for (const auto &node : objects.second) {
        walk(node);
      }
    }
  }
}
