/*
    Stride is licensed under the terms of the GNU Affero General Public License
   version 3.

    Copyright (C) 2026 Andres Cabrera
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
*/

#include "stride/stridegen/hardwareresolver.hpp"
#include "stride/stridegen/componentregistry.hpp"
#include "stride/parser/propertynode.h"
#include "stride/parser/valuenode.h"
#include "stride/utils/astquery.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <tuple>

namespace strd {

const char *hardwareKindName(HardwareKind kind) {
  switch (kind) {
  case HardwareKind::Core:
    return "core";
  case HardwareKind::Device:
    return "device";
  case HardwareKind::Board:
    // Not "board": the game library already has a `board` type.
    return "hardwareBoard";
  }
  return "";
}

namespace {

ASTNode mergeValues(const ASTNode &base, const ASTNode &over);
ASTNode mergeRecords(const std::shared_ptr<DeclarationNode> &base,
                     const std::shared_ptr<DeclarationNode> &over);

ASTNode mergeLists(const ASTNode &base, const ASTNode &over) {
  auto merged = base->deepCopy();
  auto items = merged->getChildren();
  for (const auto &item : over->getChildren()) {
    auto text = ASTQuery::valueText(item);
    auto existing =
        text.empty()
            ? items.end()
            : std::find_if(items.begin(), items.end(),
                           [&](const ASTNode &candidate) {
                             return ASTQuery::valueText(candidate) == text;
                           });
    if (existing == items.end()) {
      items.push_back(item->deepCopy());
    } else if (item->getNodeType() == AST::Declaration) {
      // The same named entry of the same type in two layers (a device's
      // `openocd OpenOCD { target: }` and its board's `openocd OpenOCD
      // { interface: }`) merges key by key; a different type replaces it.
      auto baseDecl = (*existing)->getNodeType() == AST::Declaration
                          ? std::static_pointer_cast<DeclarationNode>(*existing)
                          : nullptr;
      auto overDecl = std::static_pointer_cast<DeclarationNode>(item);
      *existing = (baseDecl &&
                   baseDecl->getEntityType() == overDecl->getEntityType())
                      ? mergeRecords(baseDecl, overDecl)
                      : item->deepCopy();
    }
  }
  merged->setChildren(items);
  return merged;
}

ASTNode mergeRecords(const std::shared_ptr<DeclarationNode> &base,
                     const std::shared_ptr<DeclarationNode> &over) {
  auto merged = std::static_pointer_cast<DeclarationNode>(base->deepCopy());
  for (const auto &prop : over->getProperties()) {
    auto existing = merged->getPropertyValue(prop->getName());
    if (existing) {
      merged->replacePropertyValue(prop->getName(),
                                   mergeValues(existing, prop->getValue()));
    } else {
      merged->addProperty(
          std::static_pointer_cast<PropertyNode>(prop->deepCopy()));
    }
  }
  return merged;
}

ASTNode mergeValues(const ASTNode &base, const ASTNode &over) {
  if (!base) {
    return over ? over->deepCopy() : nullptr;
  }
  if (!over) {
    return base;
  }
  if (base->getNodeType() == AST::List && over->getNodeType() == AST::List) {
    return mergeLists(base, over);
  }
  auto baseRec = ASTQuery::asAnonymousRecord(base);
  auto overRec = ASTQuery::asAnonymousRecord(over);
  if (baseRec && overRec &&
      baseRec->getEntityType() == overRec->getEntityType()) {
    return mergeRecords(baseRec, overRec);
  }
  return over->deepCopy();
}

std::optional<int64_t> intOf(const ASTNode &node) {
  if (node && node->getNodeType() == AST::Int) {
    return std::static_pointer_cast<ValueNode>(node)->getIntValue();
  }
  return std::nullopt;
}

std::optional<bool> switchOf(const ASTNode &node) {
  if (node && node->getNodeType() == AST::Switch) {
    return std::static_pointer_cast<ValueNode>(node)->getSwitchValue();
  }
  return std::nullopt;
}

std::vector<ASTNode> listItems(const ASTNode &node) {
  if (node && node->getNodeType() == AST::List) {
    return node->getChildren();
  }
  return {};
}

std::shared_ptr<DeclarationNode> asDeclaration(const ASTNode &node) {
  if (node && node->getNodeType() == AST::Declaration) {
    return std::static_pointer_cast<DeclarationNode>(node);
  }
  return nullptr;
}

std::string optionName(const ASTNode &node) {
  if (!node || node->getNodeType() == AST::None) {
    return {};
  }
  if (auto origin = node->getCompilerProperty("resolvedFrom")) {
    if (origin->getNodeType() == AST::Declaration) {
      return std::static_pointer_cast<DeclarationNode>(origin)->getName();
    }
  }
  if (node->getNodeType() == AST::Entity) {
    auto ns = node->getNamespaceList();
    if (!ns.empty()) {
      return std::static_pointer_cast<EntityNode>(node)->getName();
    }
  }
  return ASTQuery::valueText(node);
}

std::vector<std::string> optionNameList(const ASTNode &node) {
  std::vector<std::string> names;
  for (const auto &item : listItems(node)) {
    auto name = optionName(item);
    if (!name.empty()) {
      names.push_back(name);
    }
  }
  return names;
}

PinRoute routeFrom(const std::shared_ptr<DeclarationNode> &decl) {
  PinRoute route;
  route.function = optionName(decl->getPropertyValue("function"));
  route.select = intOf(decl->getPropertyValue("select"));
  route.reg = intOf(decl->getPropertyValue("register"));
  return route;
}

// The first of the device's peripherals of a kind (adc, dac), or "".
std::string firstPeripheralOf(const std::vector<Peripheral> &peripherals,
                              const std::string &kind) {
  for (const auto &p : peripherals) {
    if (p.kind == kind) {
      return p.name;
    }
  }
  return {};
}

// A pinFeatures adc: or dac: value. `adc: 4` is channel 4 of the device's
// first adc peripheral (ADC1 on STM32); `adc: { unit: ADC3 channel: 4 }`
// names the unit, for a channel that only another unit reaches.
void readChannel(const ASTNode &value, const std::string &kind,
                 const std::vector<Peripheral> &peripherals,
                 std::optional<int64_t> &channel, std::string &unit) {
  if (auto number = intOf(value)) {
    channel = number;
    unit = firstPeripheralOf(peripherals, kind);
  } else if (ASTQuery::asAnonymousRecord(value)) {
    channel = intOf(ASTQuery::recordValue(value, "channel"));
    unit = optionName(ASTQuery::recordValue(value, "unit"));
    if (unit.empty()) {
      unit = firstPeripheralOf(peripherals, kind);
    }
  }
}

const std::vector<std::pair<std::string, std::string>> &optionKeys() {
  static const std::vector<std::pair<std::string, std::string>> keys = {
      {"mode", "_PinModes"},       {"outputType", "_PinOutputTypes"},
      {"pull", "_PinPulls"},       {"drive", "_PinDrives"},
      {"slew", "_PinSlews"},       {"interrupt", "_PinInterrupts"},
      {"ioStandard", "_PinIoStandards"}};
  return keys;
}

bool isDefaultValue(const std::string &value) {
  static const std::set<std::string> defaults = {
      "OutputPushPull", "PullNone",      "DriveDefault",
      "SlewDefault",    "InterruptNone", "IoDefault"};
  return defaults.count(value) > 0;
}

std::string valueOf(const GpioPinConfig &pin, const std::string &key) {
  if (key == "mode") return pin.mode;
  if (key == "outputType") return pin.outputType;
  if (key == "pull") return pin.pull;
  if (key == "drive") return pin.drive;
  if (key == "slew") return pin.slew;
  if (key == "interrupt") return pin.interrupt;
  if (key == "ioStandard") return pin.ioStandard;
  return {};
}

std::string joined(const std::vector<std::string> &items) {
  std::string text;
  for (const auto &item : items) {
    text += (text.empty() ? "" : ", ") + item;
  }
  return text.empty() ? "none" : text;
}

bool contains(const std::vector<std::string> &items, const std::string &item) {
  return std::find(items.begin(), items.end(), item) != items.end();
}

std::pair<int64_t, int> fieldLocation(const GpioField &field, int bit,
                                      int width) {
  if (field.pinStride > 0) {
    return {field.reg + field.pinStride * bit, field.shift};
  }
  int offset = bit * field.bitsPerPin + field.shift;
  if (offset >= width && field.regHigh) {
    return {*field.regHigh, offset - width};
  }
  return {field.reg, offset};
}

uint64_t fieldMask(const GpioField &field) {
  if (field.bitsPerPin <= 0) {
    return 0;
  }
  return field.bitsPerPin >= 64 ? ~0ull : ((1ull << field.bitsPerPin) - 1);
}

bool isOutput(const GpioPinConfig &pin) { return pin.mode == "PinOutput"; }

class RegisterWritePlan {
public:
  enum Step { Enable, Level, Pad, Function, Mode, Interrupt, StepCount };

  RegisterWritePlan() : m_steps(StepCount) {}

  void modify(Step step, int64_t address, int width, uint64_t clear,
              uint64_t set, const std::string &reason) {
    for (auto &w : m_steps[step]) {
      if (w.address == address && w.readModify) {
        w.clearMask |= clear;
        w.setBits = (w.setBits & ~clear) | set;
        w.reason += ", " + reason;
        return;
      }
    }
    m_steps[step].push_back({address, width, true, clear, set, reason});
  }

  void store(Step step, int64_t address, int width, uint64_t value,
             const std::string &reason) {
    m_steps[step].push_back({address, width, false, 0, value, reason});
  }

  void writeField(Step step, const GpioField &field, int bit, int width,
                  int64_t code, const std::string &reason) {
    auto [address, offset] = fieldLocation(field, bit, width);
    if (offset < 0 || offset >= 64) {
      return;
    }
    uint64_t mask = fieldMask(field) << offset;
    modify(step, address, width, mask, (uint64_t(code) << offset) & mask,
           reason);
  }

  std::vector<RegisterWrite> flatten() const {
    std::vector<RegisterWrite> writes;
    for (const auto &step : m_steps) {
      writes.insert(writes.end(), step.begin(), step.end());
    }
    return writes;
  }

private:
  std::vector<std::vector<RegisterWrite>> m_steps;
};

struct GpioPinUse {
  const GpioPinConfig *pin;
  std::string chipPin;
};

void validateDeviceFields(const ResolvedHardware &hardware,
                          std::vector<GpioError> &errors) {
  for (const auto &port : hardware.gpioPorts()) {
    for (const auto &field : port.fields) {
      if (field.options.size() != field.codes.size()) {
        errors.push_back(
            {field.file, field.line,
             "gpioField " + field.name + " of " + port.name + " has " +
                 std::to_string(field.options.size()) + " options but " +
                 std::to_string(field.codes.size()) + " codes"});
      }
    }
  }
}

// The words of a pin caution's warning (Gpio.stride decides which pins have
// one). Here, not in Stride, so they can be translated.
std::string cautionText(const std::string &caution) {
  if (caution == "CautionStrapping") {
    return "is a strapping pin: the chip reads it at reset to choose how it "
           "boots, so what is wired to it must let it reach its boot level";
  }
  if (caution == "CautionDebug") {
    return "carries the debug port: while the program uses it, a probe can't "
           "connect";
  }
  if (caution == "CautionBoardWired") {
    return "is wired to something on the board, which the program shares";
  }
  return "needs care (" + caution + ")";
}

void validateSinglePin(const ResolvedHardware &hardware,
                       const std::string &device, const GpioPinConfig &pin,
                       std::vector<GpioError> &errors,
                       std::vector<GpioPinUse> &uses) {
  auto fail = [&](const std::string &message) {
    errors.push_back(
        {pin.file, pin.line, "gpioPin " + pin.name + ": " + message});
  };
  if (!pin.boardQualifier.empty() && !hardware.hasLayer(pin.boardQualifier)) {
    fail("'" + pin.boardQualifier + "::" + pin.label + "' names " +
         pin.boardQualifier + ", which is not in the overlay chain of " +
         hardware.name());
    return;
  }
  auto boardPin = hardware.boardPin(pin.label);
  if (!boardPin) {
    fail("board " + hardware.name() + " has no pin '" + pin.label + "'");
    return;
  }
  if (pin.mode.empty()) {
    fail("mode is required");
    return;
  }
  if (boardPin->port.empty()) {
    fail("pin '" + pin.label + "' is the package ball " +
         (boardPin->package.empty() ? std::string("(none)")
                                    : boardPin->package) +
         "; package pins need an FPGA backend, which is not supported yet");
    return;
  }
  auto port = hardware.gpioPort(boardPin->port);
  if (!port) {
    fail("pin '" + pin.label + "' names port " + boardPin->port + ", which " +
         device + " does not declare");
    return;
  }
  if (port->driverAccess) {
    fail("port " + port->name +
         " is reached through a driver (AccessDriver), which the GPIO modules "
         "don't support yet");
    return;
  }
  std::string chipPin =
      device + " pin " + port->name + "." + std::to_string(boardPin->bit);
  if (!boardPin->reservedBy.empty()) {
    fail("pin '" + pin.label + "' (" + chipPin + ") is reserved by " +
         boardPin->reservedBy + ", so a program can't use it");
    return;
  }
  if (!boardPin->caution.empty()) {
    std::string message = "gpioPin " + pin.name + ": pin '" + pin.label +
                          "' (" + chipPin + ") " +
                          cautionText(boardPin->caution);
    if (!boardPin->cautionNote.empty()) {
      message += " (" + boardPin->cautionNote + ")";
    }
    errors.push_back({pin.file, pin.line, message, true});
  }

  for (const auto &[key, typeClass] : optionKeys()) {
    auto value = valueOf(pin, key);
    auto supported = hardware.supportedValues(*boardPin, typeClass);
    if (!contains(supported, value)) {
      fail(key + " " + value + " is not supported by " + chipPin +
           " (supported: " + joined(supported) + ")");
    }
  }
  if (pin.hysteresis) {
    bool hasField = std::any_of(
        port->fields.begin(), port->fields.end(),
        [](const GpioField &f) { return f.option == "hysteresis"; });
    if (!hasField) {
      fail("hysteresis can't be changed on " + chipPin);
    }
  }

  if (!isOutput(pin)) {
    if (pin.outputType != "OutputPushPull")
      fail("outputType is set, but mode is " + pin.mode);
    if (pin.drive != "DriveDefault")
      fail("drive is set, but mode is " + pin.mode);
    if (pin.slew != "SlewDefault")
      fail("slew is set, but mode is " + pin.mode);
    if (pin.initial)
      fail("initial is set, but mode is " + pin.mode);
  }
  if (pin.mode == "PinAnalog" || pin.mode == "PinDisabled") {
    if (pin.pull != "PullNone") {
      fail("pull is set, but mode is " + pin.mode);
    }
    if (pin.interrupt != "InterruptNone") {
      fail("interrupt is set, but mode is " + pin.mode);
    }
  }
  if (pin.mode == "PinFunction") {
    if (pin.function.empty()) {
      fail("mode PinFunction needs a function");
    } else {
      bool routed = std::any_of(
          boardPin->routes.begin(), boardPin->routes.end(),
          [&](const PinRoute &r) { return r.function == pin.function; });
      if (!routed) {
        std::vector<std::string> offered;
        for (const auto &r : boardPin->routes) {
          offered.push_back(r.function);
        }
        fail("function " + pin.function + " can't be routed to " + chipPin +
             " (it offers: " + joined(offered) + ")");
      }
    }
  } else if (!pin.function.empty()) {
    fail("function is set, but mode is " + pin.mode);
  }

  uses.push_back({&pin, chipPin});
}

void checkPinConflicts(const std::vector<GpioPinUse> &uses,
                       std::vector<GpioError> &errors) {
  for (size_t i = 0; i < uses.size(); ++i) {
    for (size_t j = i + 1; j < uses.size(); ++j) {
      if (uses[i].chipPin != uses[j].chipPin) {
        continue;
      }
      const auto &a = *uses[i].pin;
      const auto &b = *uses[j].pin;
      bool same = a.mode == b.mode && a.outputType == b.outputType &&
                  a.pull == b.pull && a.drive == b.drive && a.slew == b.slew &&
                  a.interrupt == b.interrupt && a.ioStandard == b.ioStandard &&
                  a.hysteresis == b.hysteresis && a.function == b.function &&
                  a.initial == b.initial && a.activeLow == b.activeLow;
      if (!same) {
        errors.push_back({b.file, b.line,
                          "gpioPin " + b.name + " uses " + uses[j].chipPin +
                              ", which gpioPin " + a.name +
                              " also uses with different settings"});
      }
    }
  }
}

// Pins the board gives to the runtime (its console's tx and rx) can't also be
// gpioPins: the runtime would set them up for the console and the program's
// setup would silently take them back.
void checkReservedPins(const ResolvedHardware &hardware,
                       const std::vector<GpioPinConfig> &pins,
                       std::vector<GpioError> &errors) {
  const std::string usart = hardware.recordString("console", "peripheral", "");
  for (const char *role : {"tx", "rx"}) {
    const std::string label = hardware.recordString("console", role, "");
    auto reserved = label.empty() ? std::nullopt : hardware.boardPin(label);
    if (!reserved) {
      continue;
    }
    for (const auto &pin : pins) {
      auto used = hardware.boardPin(pin.label);
      if (used && used->port == reserved->port && used->bit == reserved->bit) {
        errors.push_back(
            {pin.file, pin.line,
             "gpioPin " + pin.name + " uses " + pin.label + ", which " +
                 hardware.name() + " reserves as the console's " + role +
                 " (" + usart + ")"});
      }
    }
  }
}

void emitInitialLevel(RegisterWritePlan &plan, const GpioPinConfig &pin,
                      const GpioPort &port, const PinAccess &access,
                      uint64_t pinMask) {
  if (!isOutput(pin)) {
    return;
  }
  const int width = port.width;
  bool high = pin.initial != pin.activeLow;
  if (access.openDrainEmulated) {
    plan.modify(RegisterWritePlan::Level, port.output, width, pinMask, 0,
                pin.name + " output low");
  } else if (access.writeStyle == "WriteSetClear") {
    plan.store(RegisterWritePlan::Level,
               high ? access.setAddress : access.clearAddress, width,
               high ? access.setMask : access.clearMask,
               pin.name + (high ? " high" : " low"));
  } else {
    plan.modify(RegisterWritePlan::Level, port.output, width, pinMask,
                high ? pinMask : 0, pin.name + (high ? " high" : " low"));
  }
}

void emitPadFields(RegisterWritePlan &plan, const GpioPinConfig &pin,
                   const GpioPort &port, int bit) {
  for (const auto &field : port.fields) {
    std::string value;
    if (field.option == "_PinPulls")
      value = pin.pull;
    else if (field.option == "_PinDrives")
      value = pin.drive;
    else if (field.option == "_PinSlews")
      value = pin.slew;
    else if (field.option == "_PinOutputTypes")
      value = pin.outputType;
    else if (field.option == "_PinIoStandards")
      value = pin.ioStandard;
    else
      continue;

    if (isDefaultValue(value) &&
        !(field.option == "_PinOutputTypes" && isOutput(pin))) {
      continue;
    }
    if (auto code = field.codeFor(value)) {
      plan.writeField(RegisterWritePlan::Pad, field, bit, port.width, *code,
                      pin.name + " " + value);
    }
  }
}

void emitFunctionSelect(RegisterWritePlan &plan, const GpioPinConfig &pin,
                        const BoardPin &boardPin, const GpioPort &port,
                        int bit) {
  if (pin.mode == "PinFunction") {
    for (const auto &route : boardPin.routes) {
      if (route.function != pin.function) {
        continue;
      }
      for (const auto &field : port.fields) {
        if (field.option == "_PinFunctionType" && route.select) {
          plan.writeField(RegisterWritePlan::Function, field, bit, port.width,
                          *route.select, pin.name + " " + pin.function);
        }
      }
      if (route.reg) {
        plan.store(RegisterWritePlan::Function, *route.reg, 32,
                   uint64_t(port.index * port.width + bit),
                   pin.name + " " + pin.function + " route");
      }
      break;
    }
    return;
  }
  for (const auto &field : port.fields) {
    if (field.option == "_PinFunctions") {
      if (auto code = field.codeFor("PinGpio")) {
        plan.writeField(RegisterWritePlan::Function, field, bit, port.width,
                        *code, pin.name + " GPIO");
      }
    }
  }
}

void emitPinMode(RegisterWritePlan &plan, const GpioPinConfig &pin,
                 const GpioPort &port, const PinAccess &access, int bit,
                 uint64_t pinMask) {
  if (access.openDrainEmulated) {
    bool drivesLow = !(pin.initial != pin.activeLow);
    plan.modify(RegisterWritePlan::Mode, access.dirAddress, port.width, pinMask,
                drivesLow ? pinMask : 0,
                pin.name + (drivesLow ? " drives low" : " released"));
    return;
  }
  bool modeField = false;
  for (const auto &field : port.fields) {
    if (field.option == "_PinModes") {
      if (auto code = field.codeFor(pin.mode)) {
        plan.writeField(RegisterWritePlan::Mode, field, bit, port.width, *code,
                        pin.name + " " + pin.mode);
        modeField = true;
      }
    }
  }
  if (!modeField && pin.mode != "PinFunction") {
    bool output = isOutput(pin);
    if (port.direction) {
      plan.modify(RegisterWritePlan::Mode, *port.direction, port.width, pinMask,
                  output ? pinMask : 0,
                  pin.name + (output ? " output" : " input"));
    } else if (port.directionSet && port.directionClear) {
      plan.store(RegisterWritePlan::Mode,
                 output ? *port.directionSet : *port.directionClear, port.width,
                 pinMask, pin.name + (output ? " output" : " input"));
    }
  }
}

// Hardware interrupt sense and mask registers, after pin mode/pull setup.
void emitInterruptSetup(RegisterWritePlan &plan, const GpioPinConfig &pin,
                        const BoardPin &boardPin, const GpioPort &port,
                        uint64_t pinMask) {
  if (pin.interrupt == "InterruptNone" || !boardPin.interruptSource) {
    return;
  }
  const auto &isrc = *boardPin.interruptSource;
  if (isrc.senseField) {
    if (auto code = isrc.senseField->codeFor(pin.interrupt)) {
      plan.writeField(RegisterWritePlan::Interrupt, *isrc.senseField, 0,
                      port.width, *code, pin.name + " " + pin.interrupt);
    }
  }
  if (isrc.pinMaskRegister) {
    plan.modify(RegisterWritePlan::Interrupt, *isrc.pinMaskRegister, port.width,
                pinMask, pinMask, pin.name + " interrupt pin mask");
  }
  if (isrc.enableBit >= 0 && isrc.enableBit < 64) {
    const uint64_t enMask = uint64_t(1) << isrc.enableBit;
    plan.modify(RegisterWritePlan::Interrupt, isrc.enableRegister, port.width,
                enMask, enMask, pin.name + " interrupt enable");
  }
}

} // namespace

// ResolvedHardware -----------------------------------------------------------

const std::string &ResolvedHardware::name() const {
  static const std::string empty;
  return m_chain.empty() ? empty : m_chain.back().name;
}

std::string ResolvedHardware::layerName(HardwareKind kind) const {
  for (auto it = m_chain.rbegin(); it != m_chain.rend(); ++it) {
    if (it->kind == kind) {
      return it->name;
    }
  }
  return {};
}

ASTNode ResolvedHardware::property(const std::string &name) const {
  auto it = m_properties.find(name);
  return it == m_properties.end() ? nullptr : it->second;
}

bool ResolvedHardware::hasProperty(const std::string &name) const {
  auto value = property(name);
  return value && value->getNodeType() != AST::None;
}

std::string
ResolvedHardware::stringProperty(const std::string &name,
                                 const std::string &defaultValue) const {
  auto text = ASTQuery::valueText(property(name));
  return text.empty() ? defaultValue : text;
}

std::optional<int64_t>
ResolvedHardware::intProperty(const std::string &name) const {
  return intOf(property(name));
}

std::vector<std::string>
ResolvedHardware::nameListProperty(const std::string &name) const {
  std::vector<std::string> names;
  auto value = property(name);
  if (!value || value->getNodeType() == AST::None) {
    return names;
  }
  if (value->getNodeType() == AST::List) {
    for (const auto &item : value->getChildren()) {
      auto text = ASTQuery::valueText(item);
      if (!text.empty()) {
        names.push_back(text);
      }
    }
  } else {
    auto text = ASTQuery::valueText(value);
    if (!text.empty()) {
      names.push_back(text);
    }
  }
  return names;
}

ASTNode ResolvedHardware::recordValue(const std::string &record,
                                      const std::string &key) const {
  return ASTQuery::recordValue(property(record), key);
}

std::string
ResolvedHardware::recordString(const std::string &record, const std::string &key,
                               const std::string &defaultValue) const {
  auto text = ASTQuery::valueText(recordValue(record, key));
  return text.empty() ? defaultValue : text;
}

std::optional<int64_t>
ResolvedHardware::recordInt(const std::string &record,
                            const std::string &key) const {
  return intOf(recordValue(record, key));
}

std::vector<std::string>
ResolvedHardware::recordKeys(const std::string &record) const {
  std::vector<std::string> keys;
  if (auto decl = ASTQuery::asAnonymousRecord(property(record))) {
    for (const auto &prop : decl->getProperties()) {
      keys.push_back(prop->getName());
    }
  }
  return keys;
}

std::shared_ptr<DeclarationNode>
ResolvedHardware::entry(const std::string &list,
                        const std::string &name) const {
  auto value = property(list);
  if (!value || value->getNodeType() != AST::List) {
    return nullptr;
  }
  for (const auto &item : value->getChildren()) {
    if (item && item->getNodeType() == AST::Declaration &&
        std::static_pointer_cast<DeclarationNode>(item)->getName() == name) {
      return std::static_pointer_cast<DeclarationNode>(item);
    }
  }
  return nullptr;
}

std::string ResolvedHardware::entryString(const std::string &list,
                                          const std::string &name,
                                          const std::string &key) const {
  auto decl = entry(list, name);
  return decl ? ASTQuery::valueText(decl->getPropertyValue(key))
              : std::string();
}

std::optional<int64_t> ResolvedHardware::entryInt(const std::string &list,
                                                  const std::string &name,
                                                  const std::string &key) const {
  auto decl = entry(list, name);
  return decl ? intOf(decl->getPropertyValue(key)) : std::nullopt;
}

bool ResolvedHardware::hasLayer(const std::string &name) const {
  return std::any_of(m_chain.begin(), m_chain.end(),
                     [&](const HardwareLayer &layer) {
                       return layer.name == name;
                     });
}

std::vector<Peripheral> ResolvedHardware::peripherals() const {
  std::vector<Peripheral> result;
  for (const auto &item : listItems(property("peripherals"))) {
    auto decl = asDeclaration(item);
    if (!decl) {
      continue;
    }
    Peripheral p;
    p.name = decl->getName();
    p.kind = decl->getEntityType();
    p.base = intOf(decl->getCompilerProperty("_at"));
    p.ip = ASTQuery::valueText(decl->getPropertyValue("ip"));
    p.clock = ASTQuery::valueText(decl->getPropertyValue("clock"));
    if (auto enable = decl->getPropertyValue("clockGate")) {
      p.enableRegister = intOf(ASTQuery::recordValue(enable, "register"));
      p.enableBit = static_cast<int>(
          intOf(ASTQuery::recordValue(enable, "bit")).value_or(0));
    }
    for (const auto &alias : listItems(decl->getPropertyValue("alsoAs"))) {
      const std::string kind = ASTQuery::valueText(alias);
      if (!kind.empty()) {
        p.alsoAs.push_back(kind);
      }
    }
    p.declaration = decl;
    result.push_back(std::move(p));
  }
  return result;
}

std::optional<Peripheral>
ResolvedHardware::peripheral(const std::string &name) const {
  for (auto &p : peripherals()) {
    if (p.name == name) {
      return p;
    }
  }
  return std::nullopt;
}

std::vector<I2cPortConfig> ResolvedHardware::i2cPorts() const {
  std::vector<I2cPortConfig> result;
  for (const auto &item : listItems(property("buses"))) {
    auto decl = asDeclaration(item);
    if (!decl || decl->getEntityType() != "i2cPort") {
      continue;
    }
    result.push_back(I2cPortConfig::fromDeclaration(decl));
  }
  return result;
}

std::optional<I2cPortConfig>
ResolvedHardware::i2cPort(const std::string &name) const {
  for (auto &p : i2cPorts()) {
    if (p.name == name) {
      return p;
    }
  }
  return std::nullopt;
}

std::vector<I2cDeviceConfig> ResolvedHardware::i2cDevices() const {
  std::vector<I2cDeviceConfig> raw;
  for (const auto &item : listItems(property("busDevices"))) {
    auto decl = asDeclaration(item);
    if (!decl || decl->getEntityType() != "i2cDevice") {
      continue;
    }
    raw.push_back(I2cDeviceConfig::fromDeclaration(decl));
  }
  // Resolve aliases: inherit port/address/limits/sideband pins from the target
  // device while keeping `aliases` populated so conflict checks know it refers
  // to the same physical chip.
  std::map<std::string, size_t> byName;
  for (size_t i = 0; i < raw.size(); ++i) {
    byName[raw[i].name] = i;
  }
  for (auto &dev : raw) {
    if (dev.aliases.empty()) {
      continue;
    }
    std::set<std::string> visited{dev.name};
    std::string targetName = dev.aliases;
    const I2cDeviceConfig *target = nullptr;
    while (!targetName.empty()) {
      if (!visited.insert(targetName).second) {
        target = nullptr;
        break;
      }
      auto it = byName.find(targetName);
      if (it == byName.end()) {
        target = nullptr;
        break;
      }
      const auto &cand = raw[it->second];
      if (cand.aliases.empty()) {
        target = &cand;
        break;
      }
      targetName = cand.aliases;
    }
    if (target) {
      if (dev.port.empty()) {
        dev.port = target->port;
        dev.portBoardQualifier = target->portBoardQualifier;
      }
      if (!dev.address) {
        dev.address = target->address;
        dev.addressBits = target->addressBits;
      }
      if (!dev.maxSpeedHz) {
        dev.maxSpeedHz = target->maxSpeedHz;
      }
      if (dev.resetPin.empty()) {
        dev.resetPin = target->resetPin;
      }
      if (dev.irqPin.empty()) {
        dev.irqPin = target->irqPin;
      }
    }
  }
  return raw;
}

std::optional<I2cDeviceConfig>
ResolvedHardware::i2cDevice(const std::string &name) const {
  for (auto &d : i2cDevices()) {
    if (d.name == name) {
      return d;
    }
  }
  return std::nullopt;
}

std::string Flasher::string(const std::string &key,
                            const std::string &defaultValue) const {
  const std::string text =
      declaration ? ASTQuery::valueText(declaration->getPropertyValue(key))
                  : std::string();
  return text.empty() ? defaultValue : text;
}

std::optional<int64_t> Flasher::integer(const std::string &key) const {
  return declaration ? intOf(declaration->getPropertyValue(key))
                     : std::nullopt;
}

bool Flasher::flag(const std::string &key, bool defaultValue) const {
  auto value = declaration ? declaration->getPropertyValue(key) : nullptr;
  if (value && value->getNodeType() == AST::Switch) {
    return std::static_pointer_cast<ValueNode>(value)->getSwitchValue();
  }
  return defaultValue;
}

std::string Flasher::recordString(const std::string &record,
                                  const std::string &key) const {
  return declaration ? ASTQuery::valueText(ASTQuery::recordValue(
                           declaration->getPropertyValue(record), key))
                     : std::string();
}

std::vector<Flasher> ResolvedHardware::flashers() const {
  std::vector<Flasher> result;
  for (const auto &item : listItems(property("flashers"))) {
    if (auto decl = asDeclaration(item)) {
      result.push_back({decl->getName(), decl->getEntityType(), decl});
    }
  }
  return result;
}

std::optional<Flasher>
ResolvedHardware::flasher(const std::string &kindOrName) const {
  for (auto &f : flashers()) {
    if (f.kind == kindOrName || f.name == kindOrName) {
      return f;
    }
  }
  return std::nullopt;
}

std::optional<Flasher> ResolvedHardware::defaultFlasher() const {
  const std::string chosen = stringProperty("defaultFlasher");
  if (!chosen.empty()) {
    return flasher(chosen);
  }
  auto all = flashers();
  if (all.empty()) {
    return std::nullopt;
  }
  return all.front();
}

void ResolvedHardware::ensureGpioCache() const {
  if (m_gpioCacheBuilt) {
    return;
  }
  m_gpioCacheBuilt = true;

  // Registers shared by every port of the device, as offsets from a port's
  // base: gpioLayout: { input: 0x10 output: 0x14 fields: [...] }.
  const ASTNode layout = property("gpioLayout");
  int portIndex = 0;
  for (const auto &item : listItems(property("ports"))) {
    auto decl = asDeclaration(item);
    if (!decl) {
      continue;
    }
    GpioPort port;
    port.name = decl->getName();
    port.index = portIndex++;
    port.base = intOf(decl->getCompilerProperty("_at"));
    const bool useLayout = port.base && layout;
    // A value the port states, else the layout's.
    auto value = [&](const std::string &key) -> ASTNode {
      if (auto own = decl->getPropertyValue(key)) {
        return own;
      }
      return useLayout ? ASTQuery::recordValue(layout, key) : nullptr;
    };
    // An address the port states, else base + the layout's offset.
    auto address = [&](const ASTNode &own,
                       const ASTNode &offset) -> std::optional<int64_t> {
      if (auto v = intOf(own)) {
        return v;
      }
      if (useLayout) {
        if (auto off = intOf(offset)) {
          return *port.base + *off;
        }
      }
      return std::nullopt;
    };
    auto portAddress = [&](const std::string &key) {
      return address(decl->getPropertyValue(key),
                     useLayout ? ASTQuery::recordValue(layout, key) : nullptr);
    };
    port.width = static_cast<int>(intOf(value("width")).value_or(8));
    port.output = portAddress("output").value_or(0);
    port.input = portAddress("input").value_or(0);
    port.direction = portAddress("direction");
    port.outputSet = portAddress("outputSet");
    port.outputClear = portAddress("outputClear");
    port.outputToggle = portAddress("outputToggle");
    port.directionSet = portAddress("directionSet");
    port.directionClear = portAddress("directionClear");
    port.setShift = static_cast<int>(intOf(value("setShift")).value_or(0));
    port.clearShift = static_cast<int>(intOf(value("clearShift")).value_or(0));
    if (auto enable = value("clockGate")) {
      port.enableRegister = intOf(ASTQuery::recordValue(enable, "register"));
      port.enableBit =
          static_cast<int>(intOf(ASTQuery::recordValue(enable, "bit"))
                               .value_or(0));
    }
    port.driverAccess = optionName(value("access")) == "AccessDriver";
    if (auto iv = value("interruptVector");
        iv && iv->getNodeType() == AST::String) {
      port.interruptVector = ASTQuery::valueText(iv);
    }
    // Fields the port lists are absolute; the layout's are offsets.
    const bool ownFields = decl->getPropertyValue("fields") != nullptr;
    for (const auto &fieldItem : listItems(value("fields"))) {
      auto fieldDecl = asDeclaration(fieldItem);
      if (!fieldDecl) {
        continue;
      }
      auto fieldAddress = [&](const std::string &key) {
        auto v = fieldDecl->getPropertyValue(key);
        return ownFields ? intOf(v) : address(nullptr, v);
      };
      GpioField field;
      field.name = fieldDecl->getName();
      field.file = fieldDecl->getFilename();
      field.line = fieldDecl->getLine();
      field.option = optionName(fieldDecl->getPropertyValue("option"));
      field.reg = fieldAddress("register").value_or(0);
      field.regHigh = fieldAddress("registerHigh");
      field.bitsPerPin = static_cast<int>(
          intOf(fieldDecl->getPropertyValue("bitsPerPin")).value_or(1));
      field.shift = static_cast<int>(
          intOf(fieldDecl->getPropertyValue("shift")).value_or(0));
      field.pinStride =
          intOf(fieldDecl->getPropertyValue("pinStride")).value_or(0);
      field.options = optionNameList(fieldDecl->getPropertyValue("options"));
      for (const auto &code : listItems(fieldDecl->getPropertyValue("codes"))) {
        field.codes.push_back(intOf(code).value_or(0));
      }
      port.fields.push_back(std::move(field));
    }
    m_cachedPorts.push_back(std::move(port));
  }

  std::map<std::pair<std::string, int64_t>, std::shared_ptr<DeclarationNode>>
      features;
  for (const auto &item : listItems(property("pinFeatures"))) {
    if (auto decl = asDeclaration(item)) {
      auto port = ASTQuery::valueText(decl->getPropertyValue("port"));
      auto bit = intOf(decl->getPropertyValue("bit"));
      if (!port.empty() && bit) {
        features[{port, *bit}] = decl;
      }
    }
  }

  const std::vector<Peripheral> devicePeripherals = peripherals();

  std::vector<PinRoute> anyRoutes;
  for (const auto &routeItem :
       listItems(ASTQuery::recordValue(property("gpio"), "anyPinRoutes"))) {
    if (auto routeDecl = asDeclaration(routeItem)) {
      anyRoutes.push_back(routeFrom(routeDecl));
    }
  }

  for (const auto &item : listItems(property("pins"))) {
    auto decl = asDeclaration(item);
    if (!decl) {
      continue;
    }
    BoardPin pin;
    pin.label = decl->getName();
    pin.port = ASTQuery::valueText(decl->getPropertyValue("port"));
    if (pin.port == "none") {
      pin.port.clear();
    }
    pin.bit =
        static_cast<int>(intOf(decl->getPropertyValue("bit")).value_or(-1));
    auto package = decl->getPropertyValue("packagePin");
    if (package && package->getNodeType() == AST::String) {
      pin.package = ASTQuery::valueText(package);
    }
    auto feature = features.find({pin.port, pin.bit});
    if (feature != features.end()) {
      auto f = feature->second;
      pin.modes = optionNameList(f->getPropertyValue("modes"));
      pin.interrupts = optionNameList(f->getPropertyValue("interrupts"));
      if (auto isrc = asDeclaration(f->getPropertyValue("interruptSource"))) {
        auto vecProp = isrc->getPropertyValue("vector");
        if (vecProp && vecProp->getNodeType() == AST::String) {
          pin.interruptVector = ASTQuery::valueText(vecProp);
        }
      }
      readChannel(f->getPropertyValue("adc"), "adc", devicePeripherals,
                  pin.adc, pin.adcUnit);
      readChannel(f->getPropertyValue("dac"), "dac", devicePeripherals,
                  pin.dac, pin.dacUnit);
      for (const auto &routeItem : listItems(f->getPropertyValue("routes"))) {
        if (auto routeDecl = asDeclaration(routeItem)) {
          pin.routes.push_back(routeFrom(routeDecl));
        }
      }
      auto reserved = f->getPropertyValue("reservedBy");
      if (reserved && reserved->getNodeType() == AST::String) {
        pin.reservedBy = ASTQuery::valueText(reserved);
      }
      pin.caution = optionName(f->getPropertyValue("caution"));
      auto cautionNote = f->getPropertyValue("cautionNote");
      if (cautionNote && cautionNote->getNodeType() == AST::String) {
        pin.cautionNote = ASTQuery::valueText(cautionNote);
      }
      if (auto limits = f->getPropertyValue("limits")) {
        for (const auto &option : optionKeys()) {
          if (auto allowed = ASTQuery::recordValue(limits, option.first)) {
            pin.limits[option.first] = optionNameList(allowed);
          }
        }
      }
      if (auto isrcNode = f->getPropertyValue("interruptSource")) {
        if (auto isrcDecl = asDeclaration(isrcNode)) {
          GpioInterruptSource isrc;
          isrc.vector = ASTQuery::valueText(isrcDecl->getPropertyValue("vector"));
          isrc.enableRegister = intOf(isrcDecl->getPropertyValue("enableRegister")).value_or(0);
          isrc.enableBit = static_cast<int>(intOf(isrcDecl->getPropertyValue("enableBit")).value_or(0));
          isrc.pinMaskRegister = intOf(isrcDecl->getPropertyValue("pinMaskRegister"));
          if (auto sfNode = isrcDecl->getPropertyValue("senseField")) {
            if (auto sfDecl = asDeclaration(sfNode)) {
              GpioField field;
              field.name = sfDecl->getName();
              field.file = sfDecl->getFilename();
              field.line = sfDecl->getLine();
              field.option = optionName(sfDecl->getPropertyValue("option"));
              field.reg = intOf(sfDecl->getPropertyValue("register")).value_or(0);
              field.regHigh = intOf(sfDecl->getPropertyValue("registerHigh"));
              field.bitsPerPin = static_cast<int>(intOf(sfDecl->getPropertyValue("bitsPerPin")).value_or(1));
              field.shift = static_cast<int>(intOf(sfDecl->getPropertyValue("shift")).value_or(0));
              field.pinStride = intOf(sfDecl->getPropertyValue("pinStride")).value_or(0);
              field.options = optionNameList(sfDecl->getPropertyValue("options"));
              for (const auto &code : listItems(sfDecl->getPropertyValue("codes"))) {
                field.codes.push_back(intOf(code).value_or(0));
              }
              isrc.senseField = field;
            }
          }
          if (!isrc.vector.empty() && isrc.enableRegister != 0) {
            pin.interruptSource = isrc;
          }
        }
      }
    }
    if (pin.interruptVector.empty()) {
      if (const auto gp = gpioPort(pin.port);
          gp && !gp->interruptVector.empty()) {
        pin.interruptVector = gp->interruptVector;
      }
    }
    pin.routes.insert(pin.routes.end(), anyRoutes.begin(), anyRoutes.end());
    m_cachedPins.push_back(std::move(pin));
  }

  // What the board says about a label (reservedBy, caution, cautionNote)
  // holds for the chip pin, so for every label of it. The chip's own
  // caution comes first; the board's note is added to it.
  struct BoardSays {
    std::string reservedBy, caution, cautionNote;
  };
  std::map<std::pair<std::string, int>, BoardSays> byChipPin;
  for (const auto &item : listItems(property("pins"))) {
    auto decl = asDeclaration(item);
    if (!decl) {
      continue;
    }
    const std::string port = ASTQuery::valueText(decl->getPropertyValue("port"));
    const int bit =
        static_cast<int>(intOf(decl->getPropertyValue("bit")).value_or(-1));
    if (port.empty() || port == "none" || bit < 0) {
      continue;
    }
    auto &says = byChipPin[{port, bit}];
    auto text = [&](const char *key) {
      auto value = decl->getPropertyValue(key);
      return value && value->getNodeType() == AST::String
                 ? ASTQuery::valueText(value)
                 : std::string();
    };
    if (says.reservedBy.empty()) {
      says.reservedBy = text("reservedBy");
    }
    if (says.caution.empty()) {
      says.caution = optionName(decl->getPropertyValue("caution"));
    }
    if (says.cautionNote.empty()) {
      says.cautionNote = text("cautionNote");
    }
  }
  for (auto &pin : m_cachedPins) {
    auto says = byChipPin.find({pin.port, pin.bit});
    if (says == byChipPin.end()) {
      continue;
    }
    if (pin.reservedBy.empty()) {
      pin.reservedBy = says->second.reservedBy;
    }
    if (pin.caution.empty()) {
      pin.caution = says->second.caution;
    }
    if (!says->second.cautionNote.empty()) {
      pin.cautionNote = pin.cautionNote.empty()
                            ? says->second.cautionNote
                            : pin.cautionNote + "; " + says->second.cautionNote;
    }
  }
}

const std::vector<GpioPort> &ResolvedHardware::gpioPorts() const {
  ensureGpioCache();
  return m_cachedPorts;
}

std::optional<GpioPort>
ResolvedHardware::gpioPort(const std::string &name) const {
  for (const auto &port : gpioPorts()) {
    if (port.name == name) {
      return port;
    }
  }
  return std::nullopt;
}

const std::vector<BoardPin> &ResolvedHardware::boardPins() const {
  ensureGpioCache();
  return m_cachedPins;
}

std::optional<BoardPin>
ResolvedHardware::boardPin(const std::string &label) const {
  for (const auto &pin : boardPins()) {
    if (pin.label == label) {
      return pin;
    }
  }
  return std::nullopt;
}

std::vector<std::string>
ResolvedHardware::supportedValues(const BoardPin &pin,
                                  const std::string &option) const {
  std::vector<std::string> values;
  auto add = [&](const std::string &value) {
    if (!value.empty() && !contains(values, value)) {
      values.push_back(value);
    }
  };
  static const std::map<std::string, std::string> defaults = {
      {"_PinOutputTypes", "OutputPushPull"}, {"_PinPulls", "PullNone"},
      {"_PinDrives", "DriveDefault"},        {"_PinSlews", "SlewDefault"},
      {"_PinInterrupts", "InterruptNone"},   {"_PinIoStandards", "IoDefault"}};
  if (auto def = defaults.find(option); def != defaults.end()) {
    add(def->second);
  }
  if (auto port = gpioPort(pin.port)) {
    if (option == "_PinModes" &&
        (port->direction || (port->directionSet && port->directionClear))) {
      add("PinInput");
      add("PinOutput");
    }
    for (const auto &field : port->fields) {
      if (field.option == option) {
        for (size_t i = 0; i < field.options.size() && i < field.codes.size();
             ++i) {
          add(field.options[i]);
        }
      }
    }
  }
  if (option == "_PinModes") {
    for (const auto &mode : pin.modes) {
      add(mode);
    }
    if (pin.adc || pin.dac) {
      add("PinAnalog");
    }
    if (!pin.routes.empty()) {
      add("PinFunction");
    }
  }
  if (option == "_PinInterrupts") {
    for (const auto &kind : optionNameList(
             ASTQuery::recordValue(property("gpio"), "interrupts"))) {
      add(kind);
    }
    for (const auto &kind : pin.interrupts) {
      add(kind);
    }
  }
  for (const auto &value :
       optionNameList(ASTQuery::recordValue(property("gpio"), "emulated"))) {
    static const std::map<std::string, std::string> owner = {
        {"OutputOpenDrain", "_PinOutputTypes"},
        {"OutputOpenSource", "_PinOutputTypes"},
        {"PullUp", "_PinPulls"},
        {"PullDown", "_PinPulls"}};
    auto it = owner.find(value);
    if (it != owner.end() && it->second == option) {
      add(value);
    }
  }
  // The pin's limits keep only what it allows, of what the device offers.
  for (const auto &[key, typeClass] : optionKeys()) {
    if (typeClass != option) {
      continue;
    }
    auto limit = pin.limits.find(key);
    if (limit != pin.limits.end()) {
      std::vector<std::string> allowed;
      for (const auto &value : values) {
        if (contains(limit->second, value)) {
          allowed.push_back(value);
        }
      }
      values = std::move(allowed);
    }
  }
  return values;
}

// HardwareResolver -----------------------------------------------------------

HardwareResolver::HardwareResolver(std::string strideroot)
    : m_strideroot(std::move(strideroot)) {}

namespace {

std::vector<std::string> subdirectoryNames(const std::filesystem::path &root) {
  std::vector<std::string> names;
  std::error_code ec;
  if (!std::filesystem::is_directory(root, ec)) {
    return names;
  }
  for (const auto &entry : std::filesystem::directory_iterator(root, ec)) {
    if (entry.is_directory(ec)) {
      names.push_back(entry.path().filename().generic_string());
    }
  }
  std::sort(names.begin(), names.end());
  return names;
}

} // namespace

std::vector<std::string> HardwareResolver::platformNames() const {
  std::vector<std::string> names =
      subdirectoryNames(std::filesystem::path(m_strideroot) / "platforms");
  for (const auto &compRoot : m_componentRoots) {
    for (const auto &name :
         subdirectoryNames(std::filesystem::path(compRoot) / "platforms")) {
      if (!contains(names, name)) {
        names.push_back(name);
      }
    }
  }
  std::sort(names.begin(), names.end());
  return names;
}

std::vector<std::string> HardwareResolver::hardwareFamilies() const {
  std::vector<std::string> families =
      subdirectoryNames(std::filesystem::path(m_strideroot) / "hardware");
  for (const auto &compRoot : m_componentRoots) {
    for (const auto &family :
         subdirectoryNames(std::filesystem::path(compRoot) / "hardware")) {
      if (!contains(families, family)) {
        families.push_back(family);
      }
    }
  }
  std::sort(families.begin(), families.end());
  return families;
}

std::vector<std::vector<std::string>>
HardwareResolver::libraryFolders(const std::string &platformName) const {
  std::vector<std::vector<std::string>> groups;
  std::vector<std::string> families;
  for (const auto &family :
       subdirectoryNames(std::filesystem::path(m_strideroot) / "hardware")) {
    families.push_back(m_strideroot + "/hardware/" + family);
  }
  for (const auto &compRoot : m_componentRoots) {
    for (const auto &family :
         subdirectoryNames(std::filesystem::path(compRoot) / "hardware")) {
      families.push_back(compRoot + "/hardware/" + family);
    }
  }
  groups.push_back(families);
  // Before hardware/ existed, boards, devices and cores sat in the folder of
  // the platform that ran them, with shared cores in strideroot/cores. A root
  // or component laid out that way still works, in its old order.
  if (!platformName.empty()) {
    std::vector<std::string> activePlatform{m_strideroot + "/platforms/" +
                                            platformName};
    for (const auto &compRoot : m_componentRoots) {
      std::string p = compRoot + "/platforms/" + platformName;
      if (std::filesystem::exists(p)) {
        activePlatform.push_back(p);
      }
    }
    groups.push_back(std::move(activePlatform));
  }
  groups.push_back({m_strideroot});
  std::vector<std::string> others;
  for (const auto &platform :
       subdirectoryNames(std::filesystem::path(m_strideroot) / "platforms")) {
    if (platform != platformName) {
      others.push_back(m_strideroot + "/platforms/" + platform);
    }
  }
  for (const auto &compRoot : m_componentRoots) {
    for (const auto &platform :
         subdirectoryNames(std::filesystem::path(compRoot) / "platforms")) {
      if (platform != platformName) {
        others.push_back(compRoot + "/platforms/" + platform);
      }
    }
  }
  groups.push_back(others);
  return groups;
}

std::vector<std::string>
HardwareResolver::platformsSupporting(const ResolvedHardware &hardware) const {
  std::vector<std::string> platforms;
  std::vector<std::string> roots;
  roots.push_back(m_strideroot);
  roots.insert(roots.end(), m_componentRoots.begin(), m_componentRoots.end());

  for (const auto &root : roots) {
    for (const auto &platformName :
         subdirectoryNames(std::filesystem::path(root) / "platforms")) {
      const std::string path =
          root + "/platforms/" + platformName + "/Platform.stride";
      if (!std::filesystem::exists(path)) {
        continue;
      }
      auto tree = AST::parseFile(path.c_str(), nullptr);
      if (!tree) {
        continue;
      }
      for (const auto &child : tree->getChildren()) {
        if (!child || child->getNodeType() != AST::Declaration) {
          continue;
        }
        auto decl = std::static_pointer_cast<DeclarationNode>(child);
        if (decl->getEntityType() != "platform") {
          continue;
        }
        std::vector<std::string> devices;
        if (auto list = decl->getPropertyValue("supportedDevices");
            list && list->getNodeType() == AST::List) {
          for (const auto &item : list->getChildren()) {
            devices.push_back(ASTQuery::valueText(item));
          }
        }
        devices.push_back(
            ASTQuery::valueText(decl->getPropertyValue("defaultDevice")));
        if (std::any_of(devices.begin(), devices.end(),
                        [&](const std::string &device) {
                          return !device.empty() && hardware.hasLayer(device);
                        })) {
          if (!contains(platforms, platformName)) {
            platforms.push_back(platformName);
          }
        }
        break;
      }
    }
  }
  std::sort(platforms.begin(), platforms.end());
  return platforms;
}

std::optional<HardwareLayer>
HardwareResolver::findLayer(const std::string &platformName,
                            const std::string &name,
                            std::string *error) const {
  if (name.empty()) {
    return std::nullopt;
  }

  auto tryFile = [&](const std::string &path,
                     const std::vector<HardwareKind> &kinds)
      -> std::optional<HardwareLayer> {
    if (!std::filesystem::exists(path)) {
      return std::nullopt;
    }
    auto tree = AST::parseFile(path.c_str(), nullptr);
    if (!tree) {
      return std::nullopt;
    }
    for (HardwareKind kind : kinds) {
      const char *entityType = hardwareKindName(kind);
      for (const auto &child : tree->getChildren()) {
        if (!child || child->getNodeType() != AST::Declaration) {
          continue;
        }
        auto decl = std::static_pointer_cast<DeclarationNode>(child);
        if (decl->getEntityType() == entityType && decl->getName() == name) {
          return HardwareLayer{kind, name, path, decl};
        }
      }
    }
    return std::nullopt;
  };

  for (const auto &dir : m_searchDirectories) {
    if (auto layer = tryFile(dir + "/" + name + ".stride",
                             {HardwareKind::Board, HardwareKind::Device,
                              HardwareKind::Core})) {
      return layer;
    }
  }

  auto tryFolder =
      [&](const std::string &folder) -> std::optional<HardwareLayer> {
    if (auto layer = tryFile(folder + "/boards/" + name + ".stride",
                             {HardwareKind::Board})) {
      return layer;
    }
    if (auto layer = tryFile(folder + "/devices/" + name + ".stride",
                             {HardwareKind::Device})) {
      return layer;
    }
    return tryFile(folder + "/cores/" + name + ".stride",
                   {HardwareKind::Core});
  };

  // A board or device doesn't belong to the platform a program `use`s: the
  // platforms that run it list its device in supportedDevices
  // (platformsSupporting). Within a group of folders a name must be unique.
  for (const auto &group : libraryFolders(platformName)) {
    std::vector<HardwareLayer> found;
    for (const auto &folder : group) {
      if (auto layer = tryFolder(folder)) {
        found.push_back(*layer);
      }
    }
    if (found.size() > 1) {
      auto isFromComponentRoot = [&](const HardwareLayer &layer) {
        for (const auto &compRoot : m_componentRoots) {
          if (!compRoot.empty() && layer.path.rfind(compRoot, 0) == 0) {
            return true;
          }
        }
        return false;
      };
      auto isFromStrideRoot = [&](const HardwareLayer &layer) {
        return !isFromComponentRoot(layer) && !m_strideroot.empty() &&
               layer.path.rfind(m_strideroot, 0) == 0;
      };
      bool hasBuiltIn = false;
      bool hasExternal = false;
      for (const auto &layer : found) {
        if (isFromStrideRoot(layer)) {
          hasBuiltIn = true;
        } else {
          hasExternal = true;
        }
      }
      if (hasBuiltIn && hasExternal && !m_allowHardwareOverride) {
        if (error) {
          std::string message =
              "hardware component cannot shadow built-in '" + name + "':";
          for (const auto &layer : found) {
            message += " " + layer.path;
          }
          *error = message;
        }
        return std::nullopt;
      }
      if (hasBuiltIn && hasExternal && m_allowHardwareOverride) {
        for (const auto &layer : found) {
          if (!isFromStrideRoot(layer)) {
            return layer;
          }
        }
      }
      if (error) {
        std::string message =
            "'" + name + "' is declared in more than one place:";
        for (const auto &layer : found) {
          message += " " + layer.path;
        }
        *error = message;
      }
      return std::nullopt;
    }
    if (!found.empty()) {
      return found.front();
    }
  }
  return std::nullopt;
}

std::optional<ResolvedHardware>
HardwareResolver::resolve(const std::string &platformName,
                          const std::string &name, std::string *error) const {
  std::vector<HardwareLayer> reverseChain;
  std::set<std::string> visited;
  std::string currentName = name;

  while (!currentName.empty()) {
    if (!visited.insert(currentName).second) {
      if (error) {
        *error = "hardware overlay cycle involving '" + currentName + "'";
      }
      return std::nullopt;
    }
    std::string lookupError;
    auto layer = findLayer(platformName, currentName, &lookupError);
    if (!layer) {
      std::string message =
          lookupError.empty()
              ? "unknown board, device or core '" + currentName + "'"
              : lookupError;
      if (!reverseChain.empty()) {
        message += " (overlaid by " +
                   std::string(hardwareKindName(reverseChain.back().kind)) +
                   " '" + reverseChain.back().name + "')";
      }
      if (error) {
        *error = message;
      }
      return std::nullopt;
    }
    if (!reverseChain.empty() &&
        static_cast<int>(layer->kind) >
            static_cast<int>(reverseChain.back().kind)) {
      if (error) {
        *error = std::string(hardwareKindName(reverseChain.back().kind)) +
                 " '" + reverseChain.back().name + "' cannot overlay " +
                 hardwareKindName(layer->kind) + " '" + layer->name + "'";
      }
      return std::nullopt;
    }
    reverseChain.push_back(*layer);
    currentName = ASTQuery::valueText(
        layer->declaration->getPropertyValue("overlays"));
  }

  ResolvedHardware resolved;
  resolved.m_chain.assign(reverseChain.rbegin(), reverseChain.rend());
  for (const auto &layer : resolved.m_chain) {
    for (const auto &prop : layer.declaration->getProperties()) {
      const std::string &propName = prop->getName();
      if (propName == "overlays") {
        continue;
      }
      auto it = resolved.m_properties.find(propName);
      if (it == resolved.m_properties.end()) {
        resolved.m_properties[propName] = prop->getValue()->deepCopy();
      } else {
        it->second = mergeValues(it->second, prop->getValue());
      }
    }
  }
  return resolved;
}

namespace {

// The keys of the library's hardware types, by typeName, with the keys of the
// types each inherits.
class HardwareSchema {
public:
  static const HardwareSchema &forRoot(const std::string &strideroot) {
    static std::mutex mutex;
    static std::map<std::string, std::unique_ptr<HardwareSchema>> schemas;
    std::lock_guard<std::mutex> lock(mutex);
    auto &schema = schemas[strideroot];
    if (!schema) {
      schema = std::make_unique<HardwareSchema>(strideroot);
    }
    return *schema;
  }

  explicit HardwareSchema(const std::string &strideroot) {
    // Object has _Base; the others are what hardware files are written in.
    static const char *files[] = {"Object",     "Framework", "Gpio",
                                  "Peripheral", "Bus",       "I2c",
                                  "Flasher",    "ClockTree"};
    std::map<std::string, std::shared_ptr<DeclarationNode>> bySymbol;
    std::map<std::string, std::shared_ptr<DeclarationNode>> byTypeName;
    for (const char *file : files) {
      const std::string path =
          strideroot + "/library/1.0/" + file + ".stride";
      if (!std::filesystem::exists(path)) {
        continue;
      }
      auto tree = AST::parseFile(path.c_str(), nullptr);
      if (!tree) {
        continue;
      }
      m_trees.push_back(tree);
      for (const auto &child : tree->getChildren()) {
        auto decl = asDeclaration(child);
        if (!decl || decl->getEntityType() != "type") {
          continue;
        }
        bySymbol[decl->getName()] = decl;
        auto typeName = decl->getPropertyValue("typeName");
        if (typeName && typeName->getNodeType() == AST::String) {
          byTypeName[ASTQuery::valueText(typeName)] = decl;
        }
      }
    }
    std::function<void(const std::shared_ptr<DeclarationNode> &,
                       std::set<std::string> &, std::set<const void *> &)>
        collect = [&](const std::shared_ptr<DeclarationNode> &type,
                      std::set<std::string> &keys,
                      std::set<const void *> &seen) {
          if (!type || !seen.insert(type.get()).second) {
            return;
          }
          for (const auto &item : listItems(type->getPropertyValue("properties"))) {
            if (auto property = asDeclaration(item)) {
              auto name = ASTQuery::valueText(property->getPropertyValue("name"));
              if (!name.empty()) {
                keys.insert(name);
              }
            }
          }
          for (const auto &parent :
               listItems(type->getPropertyValue("inherits"))) {
            const std::string name = optionName(parent);
            auto it = bySymbol.find(name);
            if (it == bySymbol.end()) {
              it = byTypeName.find(name);
              if (it == byTypeName.end()) {
                continue;
              }
            }
            collect(it->second, keys, seen);
          }
        };
    for (const auto &[typeName, decl] : byTypeName) {
      std::set<const void *> seen;
      collect(decl, m_keys[typeName], seen);
    }
  }

  // No library to check against (a strideroot holding only hardware files).
  bool empty() const { return m_keys.empty(); }

  // The keys a type takes, or nullptr when the library has no such type.
  const std::set<std::string> *keys(const std::string &typeName) const {
    auto it = m_keys.find(typeName);
    return it == m_keys.end() ? nullptr : &it->second;
  }

private:
  std::vector<ASTNode> m_trees;
  std::map<std::string, std::set<std::string>> m_keys;
};

// "pin 'A0'", or "gpioCapabilities" for a typed record without a name.
std::string describeEntry(const std::shared_ptr<DeclarationNode> &decl) {
  if (ASTQuery::asAnonymousRecord(decl)) {
    return decl->getEntityType();
  }
  return decl->getEntityType() + " '" + decl->getName() + "'";
}

void checkEntry(const HardwareSchema &schema,
                const std::shared_ptr<DeclarationNode> &decl,
                const std::string &file, std::vector<GpioError> &errors);

// Checks the typed entries inside a value: a list's items, a nested record.
void checkValue(const HardwareSchema &schema, const ASTNode &value,
                const std::string &file, std::vector<GpioError> &errors) {
  if (!value) {
    return;
  }
  if (value->getNodeType() == AST::List) {
    for (const auto &item : value->getChildren()) {
      checkValue(schema, item, file, errors);
    }
  } else if (auto decl = asDeclaration(value)) {
    checkEntry(schema, decl, file, errors);
  }
}

void checkEntry(const HardwareSchema &schema,
                const std::shared_ptr<DeclarationNode> &decl,
                const std::string &file, std::vector<GpioError> &errors) {
  const std::string &type = decl->getEntityType();
  // An untyped `{ register: bit: }` record has no schema to check against.
  const std::set<std::string> *keys = type.empty() ? nullptr : schema.keys(type);
  if (!type.empty() && !keys) {
    errors.push_back({file, decl->getLine(),
                      "unknown hardware entry type '" + type + "' (" +
                          describeEntry(decl) + ")"});
  }
  for (const auto &prop : decl->getProperties()) {
    if (keys && !keys->count(prop->getName())) {
      std::string message =
          describeEntry(decl) + " has no property '" + prop->getName() + "'";
      // Every type takes inherits and meta; they would only be noise here.
      std::vector<std::string> own;
      for (const auto &key : *keys) {
        if (key != "inherits" && key != "meta") {
          own.push_back(key);
        }
      }
      if (own.size() <= 12) {
        message += "; " + type + " takes " + joined(own);
      }
      errors.push_back({file, prop->getLine() > 0 ? prop->getLine()
                                                  : decl->getLine(),
                        message});
    }
    checkValue(schema, prop->getValue(), file, errors);
  }
}

// adc: 4, or adc: { unit: ADC3 channel: 4 } where ADC3 is an adc peripheral.
void checkChannel(const std::shared_ptr<DeclarationNode> &feature,
                  const std::string &kind,
                  const std::vector<Peripheral> &peripherals,
                  std::vector<GpioError> &errors) {
  auto value = feature->getPropertyValue(kind);
  if (!value || value->getNodeType() == AST::None || intOf(value)) {
    return;
  }
  const std::string where = "pinFeatures '" + feature->getName() + "' " + kind;
  auto record = ASTQuery::asAnonymousRecord(value);
  if (!record || !record->getEntityType().empty()) {
    errors.push_back({feature->getFilename(), feature->getLine(),
                      where + " must be a channel number or { unit: channel: }"});
    return;
  }
  for (const auto &prop : record->getProperties()) {
    if (prop->getName() != "unit" && prop->getName() != "channel") {
      errors.push_back({feature->getFilename(), feature->getLine(),
                        where + " has no key '" + prop->getName() +
                            "'; it takes unit and channel"});
    }
  }
  if (!intOf(record->getPropertyValue("channel"))) {
    errors.push_back({feature->getFilename(), feature->getLine(),
                      where + " needs a channel number"});
  }
  const std::string unit = optionName(record->getPropertyValue("unit"));
  if (unit.empty()) {
    return;
  }
  std::vector<std::string> units;
  for (const auto &p : peripherals) {
    if (p.kind == kind) {
      units.push_back(p.name);
    }
  }
  if (!contains(units, unit)) {
    errors.push_back(
        {feature->getFilename(), feature->getLine(),
         where + " unit '" + unit + "' is not one of the device's " + kind +
             " peripherals" +
             (units.empty() ? std::string(" (it declares none)")
                            : " (" + joined(units) + ")")});
  }
}

} // namespace

std::vector<GpioError>
HardwareResolver::checkHardware(const ResolvedHardware &hardware) const {
  std::vector<GpioError> errors;
  const auto &schema = HardwareSchema::forRoot(m_strideroot);
  for (const auto &layer : hardware.chain()) {
    if (layer.declaration && !schema.empty()) {
      checkEntry(schema, layer.declaration, layer.path, errors);
    }
  }
  const auto peripherals = hardware.peripherals();
  for (const auto &item : listItems(hardware.property("pinFeatures"))) {
    if (auto feature = asDeclaration(item)) {
      checkChannel(feature, "adc", peripherals, errors);
      checkChannel(feature, "dac", peripherals, errors);
    }
  }
  auto i2cErrors = checkI2c(hardware);
  errors.insert(errors.end(), i2cErrors.begin(), i2cErrors.end());
  return errors;
}

void HardwareResolver::addSearchDirectory(const std::string &dir) {
  if (!dir.empty() && !contains(m_searchDirectories, dir)) {
    m_searchDirectories.push_back(dir);
  }
}

void HardwareResolver::addComponentRoot(const std::string &componentRoot) {
  if (!componentRoot.empty() && !contains(m_componentRoots, componentRoot)) {
    m_componentRoots.push_back(componentRoot);
  }
}

void HardwareResolver::addComponents(const ComponentRegistry &registry) {
  for (const auto &comp : registry.hardwareComponents()) {
    addComponentRoot(comp.rootDir);
  }
}

std::optional<int64_t> GpioField::codeFor(const std::string &value) const {
  for (size_t i = 0; i < options.size() && i < codes.size(); ++i) {
    if (options[i] == value) {
      return codes[i];
    }
  }
  return std::nullopt;
}

GpioPinConfig
GpioPinConfig::fromDeclaration(const std::shared_ptr<DeclarationNode> &decl) {
  GpioPinConfig pin;
  if (!decl) {
    return pin;
  }
  pin.name = decl->getName();
  pin.file = decl->getFilename();
  pin.line = decl->getLine();
  if (auto label = decl->getPropertyValue("pin")) {
    pin.label = ASTQuery::valueText(label);
    auto ns = label->getNamespaceList();
    if (!ns.empty()) {
      pin.boardQualifier = ns.back();
    }
  }
  auto text = [&](const char *key, std::string &target) {
    auto value = optionName(decl->getPropertyValue(key));
    if (!value.empty() && value != "none") {
      target = value;
    }
  };
  text("mode", pin.mode);
  text("outputType", pin.outputType);
  text("pull", pin.pull);
  text("drive", pin.drive);
  text("slew", pin.slew);
  text("interrupt", pin.interrupt);
  text("ioStandard", pin.ioStandard);
  text("function", pin.function);
  pin.hysteresis = switchOf(decl->getPropertyValue("hysteresis"));
  pin.activeLow = switchOf(decl->getPropertyValue("activeLow")).value_or(false);
  pin.initial = switchOf(decl->getPropertyValue("initial")).value_or(false);
  return pin;
}

std::vector<GpioError>
HardwareResolver::checkGpioPins(const ResolvedHardware &hardware,
                                const std::vector<GpioPinConfig> &pins) {
  std::vector<GpioError> errors;
  const std::string device = hardware.layerName(HardwareKind::Device);
  std::vector<GpioPinUse> uses;

  validateDeviceFields(hardware, errors);
  for (const auto &pin : pins) {
    validateSinglePin(hardware, device, pin, errors, uses);
  }
  checkPinConflicts(uses, errors);
  checkReservedPins(hardware, pins, errors);
  return errors;
}

std::optional<PinAccess>
HardwareResolver::resolvePinAccess(const ResolvedHardware &hardware,
                                   const GpioPinConfig &pin) {
  auto boardPin = hardware.boardPin(pin.label);
  if (!boardPin || boardPin->bit < 0 || boardPin->bit >= 64) {
    return std::nullopt;
  }
  auto port = hardware.gpioPort(boardPin->port);
  if (!port) {
    return std::nullopt;
  }
  PinAccess access;
  access.width = port->width;
  access.outAddress = port->output;
  access.outMask = uint64_t(1) << boardPin->bit;
  access.inAddress = port->input;
  access.inMask = access.outMask;
  if (port->outputSet && port->outputClear) {
    int setBit = boardPin->bit + port->setShift;
    int clearBit = boardPin->bit + port->clearShift;
    if (setBit < 0 || setBit >= 64 || clearBit < 0 || clearBit >= 64) {
      return std::nullopt;
    }
    access.writeStyle = "WriteSetClear";
    access.setAddress = *port->outputSet;
    access.clearAddress = *port->outputClear;
    access.setMask = uint64_t(1) << setBit;
    access.clearMask = uint64_t(1) << clearBit;
  } else {
    access.writeStyle = "WriteReadModify";
    access.setAddress = port->output;
    access.clearAddress = port->output;
    access.setMask = access.outMask;
    access.clearMask = access.outMask;
  }
  access.invert = pin.activeLow;
  if (pin.outputType == "OutputOpenDrain") {
    bool hasField = std::any_of(
        port->fields.begin(), port->fields.end(), [](const GpioField &field) {
          return field.option == "_PinOutputTypes" &&
                 field.codeFor("OutputOpenDrain").has_value();
        });
    if (!hasField && port->direction) {
      access.openDrainEmulated = true;
      access.dirAddress = *port->direction;
      access.dirMask = access.outMask;
    }
  }
  return access;
}

std::vector<RegisterWrite>
HardwareResolver::pinSetupWrites(const ResolvedHardware &hardware,
                                 const std::vector<GpioPinConfig> &pins) {
  RegisterWritePlan plan;
  std::set<std::string> enabledPorts;

  for (const auto &pin : pins) {
    auto boardPin = hardware.boardPin(pin.label);
    if (!boardPin || boardPin->bit < 0 || boardPin->bit >= 64) {
      continue;
    }
    auto port = hardware.gpioPort(boardPin->port);
    auto access = resolvePinAccess(hardware, pin);
    if (!port || !access) {
      continue;
    }

    const int bit = boardPin->bit;
    const uint64_t pinMask = uint64_t(1) << bit;
    if (port->enableRegister && enabledPorts.insert(port->name).second &&
        port->enableBit >= 0 && port->enableBit < 64) {
      const uint64_t enMask = uint64_t(1) << port->enableBit;
      plan.modify(RegisterWritePlan::Enable, *port->enableRegister, port->width,
                  enMask, enMask, port->name + " clock");
    }

    emitInitialLevel(plan, pin, *port, *access, pinMask);
    emitPadFields(plan, pin, *port, bit);
    emitFunctionSelect(plan, pin, *boardPin, *port, bit);
    emitPinMode(plan, pin, *port, *access, bit, pinMask);
    emitInterruptSetup(plan, pin, *boardPin, *port, pinMask);
  }

  return plan.flatten();
}

namespace {

std::optional<int64_t> i2cSpeedOf(const ASTNode &node) {
  if (auto v = intOf(node)) {
    return v;
  }
  const std::string name = optionName(node);
  if (name == "StandardMode") {
    return 100000;
  }
  if (name == "FastMode") {
    return 400000;
  }
  if (name == "FastModePlus") {
    return 1000000;
  }
  return std::nullopt;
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

std::string formatHex(int64_t value) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "0x%llX",
                static_cast<unsigned long long>(value));
  return buf;
}

} // namespace

I2cPortConfig
I2cPortConfig::fromDeclaration(const std::shared_ptr<DeclarationNode> &decl) {
  I2cPortConfig cfg;
  if (!decl) {
    return cfg;
  }
  cfg.name = decl->getName();
  cfg.file = decl->getFilename();
  cfg.line = decl->getLine();
  cfg.declaration = decl;
  if (auto ctrl = decl->getPropertyValue("controller")) {
    cfg.controller = optionName(ctrl);
    cfg.software = (cfg.controller == "Software");
  }
  if (auto sda = decl->getPropertyValue("sda")) {
    cfg.sda = optionName(sda);
  }
  if (auto scl = decl->getPropertyValue("scl")) {
    cfg.scl = optionName(scl);
  }
  cfg.sdaSelect = intOf(decl->getPropertyValue("sdaSelect"));
  cfg.sclSelect = intOf(decl->getPropertyValue("sclSelect"));
  if (auto speed = i2cSpeedOf(decl->getPropertyValue("speed"))) {
    cfg.speedHz = *speed;
  }
  if (auto pull = optionName(decl->getPropertyValue("pullUps"));
      !pull.empty() && pull != "none") {
    cfg.pullUps = pull;
  }
  if (auto role = optionName(decl->getPropertyValue("role"));
      !role.empty() && role != "none") {
    cfg.role = role;
  }
  if (auto timeout = intOf(decl->getPropertyValue("timeoutMs"))) {
    cfg.timeoutMs = *timeout;
  }
  return cfg;
}

I2cDeviceConfig
I2cDeviceConfig::fromDeclaration(const std::shared_ptr<DeclarationNode> &decl) {
  I2cDeviceConfig cfg;
  if (!decl) {
    return cfg;
  }
  cfg.name = decl->getName();
  cfg.file = decl->getFilename();
  cfg.line = decl->getLine();
  cfg.declaration = decl;
  if (auto port = decl->getPropertyValue("port")) {
    cfg.port = optionName(port);
    auto ns = port->getNamespaceList();
    if (!ns.empty()) {
      cfg.portBoardQualifier = ns.back();
    }
  }
  cfg.address = intOf(decl->getPropertyValue("address"));
  if (auto bits = intOf(decl->getPropertyValue("addressBits"))) {
    cfg.addressBits = static_cast<int>(*bits);
  }
  cfg.maxSpeedHz = i2cSpeedOf(decl->getPropertyValue("maxSpeed"));
  if (auto reset = decl->getPropertyValue("resetPin")) {
    cfg.resetPin = optionName(reset);
  }
  if (auto irq = decl->getPropertyValue("irqPin")) {
    cfg.irqPin = optionName(irq);
  }
  if (auto alias = decl->getPropertyValue("aliases")) {
    cfg.aliases = optionName(alias);
    auto ns = alias->getNamespaceList();
    if (!ns.empty()) {
      cfg.aliasBoardQualifier = ns.back();
    }
  }
  return cfg;
}

std::vector<GpioError> HardwareResolver::checkI2c(
    const ResolvedHardware &hardware,
    const std::vector<I2cDeviceConfig> &extraDevices,
    const std::vector<GpioPinConfig> &gpioPins) {
  std::vector<GpioError> errors;
  const auto ports = hardware.i2cPorts();
  auto devices = hardware.i2cDevices();
  for (const auto &extra : extraDevices) {
    devices.push_back(extra);
  }
  if (ports.empty() && devices.empty()) {
    return errors;
  }

  // Console pin & peripheral reservations from the board.
  const std::string consolePeripheral =
      hardware.recordString("console", "peripheral", "");
  std::map<std::string, std::string> consolePins;
  for (const char *role : {"tx", "rx"}) {
    const std::string label = hardware.recordString("console", role, "");
    if (auto pin = label.empty() ? std::nullopt : hardware.boardPin(label)) {
      consolePins[chipPinKey(*pin)] =
          "console " + std::string(role) + " (" + consolePeripheral + ")";
    }
  }

  // Unified chip-pin claim table: chipPinKey -> claimant description.
  std::map<std::string, std::string> claimedPins;
  // Hardware controller claim table: controller name -> port name.
  std::map<std::string, std::string> claimedControllers;
  std::map<std::string, I2cPortConfig> portsByName;

  for (const auto &port : ports) {
    portsByName[port.name] = port;
    bool osManaged = false;

    if (port.controller.empty()) {
      errors.push_back({port.file, port.line,
                        "i2cPort '" + port.name + "' needs a controller"});
    } else if (!port.software) {
      auto periph = hardware.peripheral(port.controller);
      if (!periph) {
        errors.push_back({port.file, port.line,
                          "i2cPort '" + port.name + "' controller '" +
                              port.controller + "' is not a peripheral of " +
                              hardware.name()});
      } else {
        const bool canDoI2c =
            periph->kind == "i2c" || contains(periph->alsoAs, "i2c");
        if (!canDoI2c) {
          errors.push_back({port.file, port.line,
                            "i2cPort '" + port.name + "' controller '" +
                                port.controller + "' is a '" + periph->kind +
                                "', not an i2c peripheral"});
        }
        osManaged = periph->ip.rfind("linux.", 0) == 0;
        if (!consolePeripheral.empty() &&
            port.controller == consolePeripheral) {
          errors.push_back({port.file, port.line,
                            "i2cPort '" + port.name + "' uses controller '" +
                                port.controller + "', which " +
                                hardware.name() + " reserves for the console"});
        }
        // PIO blocks have multiple state machines; ordinary I2C controllers
        // are exclusive to a single port.
        if (periph->kind != "pio") {
          auto [it, inserted] =
              claimedControllers.emplace(port.controller, port.name);
          if (!inserted) {
            errors.push_back({port.file, port.line,
                              "i2cPort '" + port.name + "' uses controller '" +
                                  port.controller + "', which i2cPort '" +
                                  it->second + "' already uses"});
          }
        }
      }
    }

    if (port.speedHz <= 0) {
      errors.push_back({port.file, port.line,
                        "i2cPort '" + port.name +
                            "' speed must be positive (got " +
                            std::to_string(port.speedHz) + ")"});
    }
    if (port.timeoutMs <= 0) {
      errors.push_back({port.file, port.line,
                        "i2cPort '" + port.name +
                            "' timeoutMs must be positive"});
    }
    if (port.pullUps != "ExternalPullUp" && port.pullUps != "InternalPullUp" &&
        port.pullUps != "PullUpNone") {
      errors.push_back({port.file, port.line,
                        "i2cPort '" + port.name + "' has unknown pullUps '" +
                            port.pullUps + "'"});
    }
    if (port.role != "Controller" && port.role != "Target") {
      errors.push_back({port.file, port.line,
                        "i2cPort '" + port.name + "' has unknown role '" +
                            port.role + "'"});
    }

    if (!osManaged) {
      auto checkBusPin = [&](const std::string &label, const char *signal,
                             const std::optional<int64_t> &select) {
        if (label.empty()) {
          errors.push_back({port.file, port.line,
                            "i2cPort '" + port.name + "' needs a " + signal +
                                " pin"});
          return std::optional<BoardPin>{};
        }
        auto pin = hardware.boardPin(label);
        if (!pin) {
          errors.push_back({port.file, port.line,
                            "i2cPort '" + port.name + "' " + signal + " pin '" +
                                label + "' is not a pin of " +
                                hardware.name()});
          return std::optional<BoardPin>{};
        }
        if (!pin->reservedBy.empty()) {
          errors.push_back({port.file, port.line,
                            "i2cPort '" + port.name + "' " + signal + " pin '" +
                                label + "' is reserved by " + pin->reservedBy});
        }
        const std::string key = chipPinKey(*pin);
        if (auto it = consolePins.find(key); it != consolePins.end()) {
          errors.push_back({port.file, port.line,
                            "i2cPort '" + port.name + "' " + signal + " pin '" +
                                label + "' conflicts with " + it->second});
        }
        const std::string claimant =
            "i2cPort '" + port.name + "' " + std::string(signal);
        if (auto [it, inserted] = claimedPins.emplace(key, claimant);
            !inserted) {
          errors.push_back({port.file, port.line,
                            claimant + " (" + label +
                                ") conflicts with " + it->second});
        }
        if (select && (*select < 0 || *select > 15)) {
          errors.push_back({port.file, port.line,
                            "i2cPort '" + port.name + "' " + signal +
                                "Select must be in 0..15"});
        }
        return pin;
      };

      checkBusPin(port.sda, "sda", port.sdaSelect);
      checkBusPin(port.scl, "scl", port.sclSelect);
    }
  }

  // Index devices by name for alias validation (covers both board/rig
  // busDevices and top-level rig extraDevices).
  std::map<std::string, size_t> deviceIndex;
  for (size_t i = 0; i < devices.size(); ++i) {
    deviceIndex[devices[i].name] = i;
  }

  // Duplicate address tracker: (portName, addressBits, address) -> device name.
  std::map<std::tuple<std::string, int, int64_t>, std::string> claimedAddrs;

  for (auto &dev : devices) {
    if (!dev.aliases.empty()) {
      if (!dev.aliasBoardQualifier.empty() &&
          !hardware.hasLayer(dev.aliasBoardQualifier)) {
        errors.push_back({dev.file, dev.line,
                          "i2cDevice '" + dev.name + "' aliases '" +
                              dev.aliasBoardQualifier + "::" + dev.aliases +
                              "', which is not in " + hardware.name() +
                              "'s overlay chain"});
        continue;
      }
      std::set<std::string> visited{dev.name};
      std::string cur = dev.aliases;
      const I2cDeviceConfig *target = nullptr;
      bool cycle = false;
      while (!cur.empty()) {
        if (!visited.insert(cur).second) {
          cycle = true;
          break;
        }
        auto it = deviceIndex.find(cur);
        if (it == deviceIndex.end()) {
          break;
        }
        const auto &cand = devices[it->second];
        if (cand.aliases.empty()) {
          target = &cand;
          break;
        }
        cur = cand.aliases;
      }
      if (cycle) {
        errors.push_back({dev.file, dev.line,
                          "i2cDevice '" + dev.name +
                              "' has a cyclic aliases chain"});
      } else if (!target) {
        errors.push_back({dev.file, dev.line,
                          "i2cDevice '" + dev.name + "' aliases unknown "
                              "i2cDevice '" +
                              dev.aliases + "'"});
      }
      continue;
    }

    if (!dev.portBoardQualifier.empty() &&
        !hardware.hasLayer(dev.portBoardQualifier)) {
      errors.push_back({dev.file, dev.line,
                        "i2cDevice '" + dev.name + "' port '" +
                            dev.portBoardQualifier + "::" + dev.port +
                            "' is not in " + hardware.name() +
                            "'s overlay chain"});
      continue;
    }

    const I2cPortConfig *portCfg = nullptr;
    if (dev.port.empty()) {
      errors.push_back({dev.file, dev.line,
                        "i2cDevice '" + dev.name +
                            "' needs a port (or aliases)"});
    } else {
      auto it = portsByName.find(dev.port);
      if (it == portsByName.end()) {
        errors.push_back({dev.file, dev.line,
                          "i2cDevice '" + dev.name + "' references unknown "
                              "i2cPort '" +
                              dev.port + "'"});
      } else {
        portCfg = &it->second;
      }
    }

    if (dev.addressBits != 7 && dev.addressBits != 10) {
      errors.push_back({dev.file, dev.line,
                        "i2cDevice '" + dev.name +
                            "' addressBits must be 7 or 10 (got " +
                            std::to_string(dev.addressBits) + ")"});
    }

    if (!dev.address) {
      errors.push_back({dev.file, dev.line,
                        "i2cDevice '" + dev.name + "' needs an address"});
    } else {
      const int64_t addr = *dev.address;
      if (dev.addressBits == 7) {
        if (addr < 0 || addr > 0x7F) {
          errors.push_back({dev.file, dev.line,
                            "i2cDevice '" + dev.name + "' 7-bit address " +
                                formatHex(addr) + " is out of range (0x00..0x7F)"});
        } else if (addr < 0x08 || addr > 0x77) {
          errors.push_back({dev.file, dev.line,
                            "i2cDevice '" + dev.name + "' address " +
                                formatHex(addr) +
                                " is in the reserved I2C address range",
                            true});
        }
      } else if (dev.addressBits == 10 && (addr < 0 || addr > 0x3FF)) {
        errors.push_back({dev.file, dev.line,
                          "i2cDevice '" + dev.name + "' 10-bit address " +
                              formatHex(addr) +
                              " is out of range (0x000..0x3FF)"});
      }

      if (portCfg) {
        auto key = std::make_tuple(portCfg->name, dev.addressBits, addr);
        if (auto [it, inserted] = claimedAddrs.emplace(key, dev.name);
            !inserted) {
          errors.push_back({dev.file, dev.line,
                            "i2cDevice '" + dev.name + "' uses address " +
                                formatHex(addr) + " on i2cPort '" +
                                portCfg->name + "', which i2cDevice '" +
                                it->second + "' already uses"});
        }
      }
    }

    if (dev.maxSpeedHz) {
      if (*dev.maxSpeedHz <= 0) {
        errors.push_back({dev.file, dev.line,
                          "i2cDevice '" + dev.name +
                              "' maxSpeed must be positive"});
      } else if (portCfg && portCfg->speedHz > *dev.maxSpeedHz) {
        errors.push_back({dev.file, dev.line,
                          "i2cDevice '" + dev.name + "' maxSpeed (" +
                              std::to_string(*dev.maxSpeedHz) +
                              " Hz) is lower than i2cPort '" + portCfg->name +
                              "' speed (" + std::to_string(portCfg->speedHz) +
                              " Hz)"});
      }
    }

    auto checkSideband = [&](const std::string &label, const char *role) {
      if (label.empty()) {
        return;
      }
      auto pin = hardware.boardPin(label);
      if (!pin) {
        errors.push_back({dev.file, dev.line,
                          "i2cDevice '" + dev.name + "' " + role + " '" +
                              label + "' is not a pin of " + hardware.name()});
        return;
      }
      if (!pin->reservedBy.empty()) {
        errors.push_back({dev.file, dev.line,
                          "i2cDevice '" + dev.name + "' " + role + " '" +
                              label + "' is reserved by " + pin->reservedBy});
      }
      const std::string key = chipPinKey(*pin);
      if (auto it = consolePins.find(key); it != consolePins.end()) {
        errors.push_back({dev.file, dev.line,
                          "i2cDevice '" + dev.name + "' " + role + " '" +
                              label + "' conflicts with " + it->second});
      }
      const std::string claimant =
          "i2cDevice '" + dev.name + "' " + std::string(role);
      if (auto [it, inserted] = claimedPins.emplace(key, claimant); !inserted) {
        errors.push_back({dev.file, dev.line,
                          claimant + " (" + label + ") conflicts with " +
                              it->second});
      }
    };
    checkSideband(dev.resetPin, "resetPin");
    checkSideband(dev.irqPin, "irqPin");
  }

  // Cross-check claimed I2C / sideband pins against gpioPins.
  for (const auto &gpio : gpioPins) {
    auto pin = hardware.boardPin(gpio.label);
    if (!pin) {
      continue;
    }
    const std::string key = chipPinKey(*pin);
    if (auto it = claimedPins.find(key); it != claimedPins.end()) {
      errors.push_back({gpio.file, gpio.line,
                        "gpioPin " + gpio.name + " uses " + gpio.label +
                            ", which conflicts with " + it->second});
    }
  }

  return errors;
}

} // namespace strd
