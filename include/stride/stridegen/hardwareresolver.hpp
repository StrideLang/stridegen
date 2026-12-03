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

#ifndef STRIDE_HARDWARERESOLVER_HPP
#define STRIDE_HARDWARERESOLVER_HPP

#include "stride/parser/ast.h"
#include "stride/parser/declarationnode.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace strd {

class ComponentRegistry;

// The three layers of a hardware description. Each layer names the one
// below it with `overlays:`. Boards are declared as `hardwareBoard`, since
// `board` is a game library type:
//   board  -> board or device   (hardware/<family>/boards/<Name>.stride)
//   device -> device or core    (hardware/<family>/devices/<Name>.stride)
//   core   -> core              (hardware/<family>/cores/<Name>.stride; a
//                                 family may hold only cores, e.g. cortex-m)
// No layer names its platform. The platforms that run a board are the ones
// whose Platform.stride lists one of its layers in supportedDevices.
enum class HardwareKind { Core, Device, Board };

const char *hardwareKindName(HardwareKind kind);

struct HardwareLayer {
  HardwareKind kind;
  std::string name;
  std::string path;
  std::shared_ptr<DeclarationNode> declaration;
};

// GPIO description, read from the merged layers -------------------------------

struct GpioField {
  std::string name;
  std::string file;
  int line = 0;
  std::string option; // its typeClass, such as "_PinPulls"
  int64_t reg = 0;
  std::optional<int64_t> regHigh;
  int bitsPerPin = 1;
  int shift = 0;
  int64_t pinStride = 0;
  std::vector<std::string> options;
  std::vector<int64_t> codes;
  std::optional<int64_t> codeFor(const std::string &value) const;
};

struct GpioPort {
  std::string name;
  int index = 0;
  // Base address, from `gpioPort GPIOA @ 0x40020000 { }`. A port with a base
  // takes any register it leaves out from the device's `gpioLayout`, whose
  // addresses are offsets from the base.
  std::optional<int64_t> base;
  int width = 8;
  int64_t output = 0;
  int64_t input = 0;
  std::optional<int64_t> direction;
  std::optional<int64_t> outputSet;
  std::optional<int64_t> outputClear;
  std::optional<int64_t> outputToggle;
  std::optional<int64_t> directionSet;
  std::optional<int64_t> directionClear;
  int setShift = 0;
  int clearShift = 0;
  std::optional<int64_t> enableRegister;
  int enableBit = 0;
  bool driverAccess = false;
  std::string interruptVector;
  std::vector<GpioField> fields;
};

struct PinRoute {
  std::string function;
  std::optional<int64_t> select;
  std::optional<int64_t> reg;
};

// How a pin's interrupt is enabled in hardware and which ISR vector it triggers.
struct GpioInterruptSource {
  std::string vector;
  int64_t enableRegister = 0;
  int enableBit = 0;
  std::optional<int64_t> pinMaskRegister;
  std::optional<GpioField> senseField;
};

struct BoardPin {
  std::string label;
  std::string port; // empty for an FPGA package pin
  int bit = -1;
  std::string package;
  // Added by pinFeatures: the ADC input and DAC output channels and the
  // peripheral each belongs to (ADC1, DAC). A unit is empty when the device
  // declares no adc or dac peripheral.
  std::optional<int64_t> adc;
  std::string adcUnit;
  std::optional<int64_t> dac;
  std::string dacUnit;
  std::vector<std::string> modes;      // added by pinFeatures
  std::vector<std::string> interrupts; // added by pinFeatures
  std::string interruptVector;         // added by pinFeatures (interruptSource.vector)
  std::optional<GpioInterruptSource> interruptSource;
  std::vector<PinRoute> routes;
  // What holds the pin so a program can't use it, from the device's
  // pinFeatures or any label of the chip pin on the board.
  std::string reservedBy;
  // Why a program using it gets a warning (CautionStrapping, ...) and the
  // layer's detail, from pinFeatures or the board's labels.
  std::string caution;
  std::string cautionNote;
  // pinFeatures' limits: per gpioPin option (mode, pull, ...), the only
  // values this pin allows.
  std::map<std::string, std::vector<std::string>> limits;
};

struct GpioPinConfig {
  std::string name;
  std::string file;
  int line = 0;
  std::string boardQualifier; // ArduinoUno in ArduinoUno::D2
  std::string label;
  std::string mode;
  std::string outputType = "OutputPushPull";
  std::string pull = "PullNone";
  std::string drive = "DriveDefault";
  std::string slew = "SlewDefault";
  std::string interrupt = "InterruptNone";
  std::string ioStandard = "IoDefault";
  std::string function;
  std::optional<bool> hysteresis;
  bool activeLow = false;
  bool initial = false;
  static GpioPinConfig
  fromDeclaration(const std::shared_ptr<DeclarationNode> &decl);
};

struct GpioError {
  std::string file;
  int line = 0;
  std::string message;
  bool warning = false; // a pin that needs care: the program still builds
};

struct PinAccess {
  std::string writeStyle; // WriteSetClear, WriteReadModify
  int width = 8;
  int64_t outAddress = 0;
  int64_t setAddress = 0;
  int64_t clearAddress = 0;
  uint64_t setMask = 0;
  uint64_t clearMask = 0;
  uint64_t outMask = 0;
  int64_t inAddress = 0;
  uint64_t inMask = 0;
  int64_t dirAddress = 0;
  uint64_t dirMask = 0;
  bool invert = false;
  bool openDrainEmulated = false;
};

// A peripheral instance of a device, e.g. `usart USART2 @ 0x40004400 { ... }`
// in its `peripherals` list. Drivers and runtimes are written per `ip` (the
// register-level design and version), never per chip.
struct Peripheral {
  std::string name;  // USART2
  std::string kind;  // the entity type: usart, spi, i2c, ...
  std::optional<int64_t> base;
  std::string ip;    // e.g. "stm32.usart.v1"
  std::string clock; // the clockTree node that clocks it: "Pclk1"
  std::optional<int64_t> enableRegister;
  int enableBit = 0;
  std::vector<std::string> alsoAs; // e.g. ["i2s"] on SPI2, ["i2c", ...] on PIO0
  std::shared_ptr<DeclarationNode> declaration;
};

// Wired I2C bus port declared in a board or rig `buses:` list.
struct I2cPortConfig {
  std::string name;
  std::string file;
  int line = 0;
  std::string controller; // device i2c peripheral (e.g. I2C1) or "Software"
  bool software = false;  // true when controller is I2c::Software
  std::string sda;        // board pin label
  std::string scl;        // board pin label
  std::optional<int64_t> sdaSelect;
  std::optional<int64_t> sclSelect;
  int64_t speedHz = 100000;
  std::string pullUps = "ExternalPullUp"; // ExternalPullUp, InternalPullUp, PullUpNone
  std::string role = "Controller";        // Controller, Target
  int64_t timeoutMs = 50;
  std::shared_ptr<DeclarationNode> declaration;

  static I2cPortConfig
  fromDeclaration(const std::shared_ptr<DeclarationNode> &decl);
};

// Integrated (board) or external (rig) I2C peripheral attached to an i2cPort.
struct I2cDeviceConfig {
  std::string name;
  std::string file;
  int line = 0;
  std::string port;               // i2cPort name
  std::string portBoardQualifier; // optional board qualifier on port:
  std::optional<int64_t> address;
  int addressBits = 7;
  std::optional<int64_t> maxSpeedHz;
  std::string resetPin;
  std::string irqPin;
  std::string aliases;             // integrated board i2cDevice being re-exported
  std::string aliasBoardQualifier; // optional board qualifier on aliases:
  std::shared_ptr<DeclarationNode> declaration;

  static I2cDeviceConfig
  fromDeclaration(const std::shared_ptr<DeclarationNode> &decl);
};

// An entry of a board's `flashers` list (package Flasher), merged by name
// across the device and board layers, e.g. `openocd OpenOCD { target:
// interface: speed: }`. The kind is the tool; stridec runs it.
struct Flasher {
  std::string name; // OpenOCD
  std::string kind; // the entity type: openocd, probeRs, picotool, avrdude, ...
  std::shared_ptr<DeclarationNode> declaration;

  std::string string(const std::string &key,
                     const std::string &defaultValue = "") const;
  std::optional<int64_t> integer(const std::string &key) const;
  bool flag(const std::string &key, bool defaultValue) const;
  // A value inside a record option, e.g. record("download", "windows").
  std::string recordString(const std::string &record,
                           const std::string &key) const;
};

struct RegisterWrite {
  int64_t address = 0;
  int width = 8;
  bool readModify = true;
  uint64_t clearMask = 0;
  uint64_t setBits = 0;
  std::string reason;
};

// One merged view of a board, device or core and everything it overlays.
class ResolvedHardware {
public:
  const std::vector<HardwareLayer> &chain() const { return m_chain; }
  const std::string &name() const;
  std::string layerName(HardwareKind kind) const;

  ASTNode property(const std::string &name) const;
  bool hasProperty(const std::string &name) const;
  std::string stringProperty(const std::string &name,
                             const std::string &defaultValue = "") const;
  std::optional<int64_t> intProperty(const std::string &name) const;
  std::vector<std::string> nameListProperty(const std::string &name) const;

  // A value inside a `{ key: value }` or typed anonymous record property,
  // e.g. recordValue("upload", "baud").
  ASTNode recordValue(const std::string &record, const std::string &key) const;
  std::string recordString(const std::string &record, const std::string &key,
                           const std::string &defaultValue = "") const;
  std::optional<int64_t> recordInt(const std::string &record,
                                   const std::string &key) const;
  std::vector<std::string> recordKeys(const std::string &record) const;

  std::shared_ptr<DeclarationNode> entry(const std::string &list,
                                         const std::string &name) const;
  std::string entryString(const std::string &list, const std::string &name,
                          const std::string &key) const;
  std::optional<int64_t> entryInt(const std::string &list,
                                  const std::string &name,
                                  const std::string &key) const;

  const std::map<std::string, ASTNode> &properties() const {
    return m_properties;
  }

  const std::vector<GpioPort> &gpioPorts() const;
  std::optional<GpioPort> gpioPort(const std::string &name) const;
  const std::vector<BoardPin> &boardPins() const;
  std::optional<BoardPin> boardPin(const std::string &label) const;
  std::vector<std::string> supportedValues(const BoardPin &pin,
                                           const std::string &option) const;
  bool hasLayer(const std::string &name) const;

  std::vector<Peripheral> peripherals() const;
  std::optional<Peripheral> peripheral(const std::string &name) const;

  std::vector<I2cPortConfig> i2cPorts() const;
  std::optional<I2cPortConfig> i2cPort(const std::string &name) const;
  std::vector<I2cDeviceConfig> i2cDevices() const;
  std::optional<I2cDeviceConfig> i2cDevice(const std::string &name) const;

  std::vector<Flasher> flashers() const;
  // The entry whose kind or name matches, e.g. flasher("openocd").
  std::optional<Flasher> flasher(const std::string &kindOrName) const;
  // The board's `defaultFlasher`, else the first entry.
  std::optional<Flasher> defaultFlasher() const;

private:
  friend class HardwareResolver;
  void ensureGpioCache() const;

  std::vector<HardwareLayer> m_chain;
  std::map<std::string, ASTNode> m_properties;
  mutable bool m_gpioCacheBuilt = false;
  mutable std::vector<GpioPort> m_cachedPorts;
  mutable std::vector<BoardPin> m_cachedPins;
};

class HardwareResolver {
public:
  explicit HardwareResolver(std::string strideroot);

  std::optional<ResolvedHardware> resolve(const std::string &platformName,
                                          const std::string &name,
                                          std::string *error = nullptr) const;

  // Looks in the search directories (the program's folder), then the groups
  // of libraryFolders(), each folder's boards/, devices/ and cores/. A name
  // found in two folders of one group is ambiguous: nothing is returned and
  // `error` names the files.
  std::optional<HardwareLayer> findLayer(const std::string &platformName,
                                         const std::string &name,
                                         std::string *error = nullptr) const;

  // The folders that hold boards/, devices/ and cores/, in groups searched in
  // order: every hardware/<family>; then, for roots laid out before hardware/
  // existed, the used platform's folder, strideroot itself (cores/), and the
  // other platforms' folders.
  std::vector<std::vector<std::string>>
  libraryFolders(const std::string &platformName) const;

  // The folders under strideroot/platforms and strideroot/hardware, sorted.
  std::vector<std::string> platformNames() const;
  std::vector<std::string> hardwareFamilies() const;

  // The platforms that can run this hardware: those whose Platform.stride
  // lists a layer of its chain in supportedDevices (or as defaultDevice).
  // Sorted. A board doesn't name its platform; this is how it is found.
  std::vector<std::string>
  platformsSupporting(const ResolvedHardware &hardware) const;

  const std::string &strideroot() const { return m_strideroot; }

  // Checks each file of the chain against the library's hardware types
  // (device, pin, gpioPort, uart, openocd, ...): a key its entry's type does
  // not declare, such as `analog:` on a pin, and an entry of a type the
  // library does not have. Then checks the merged adc and dac channels: a
  // unit must name one of the device's peripherals of that kind.
  std::vector<GpioError> checkHardware(const ResolvedHardware &hardware) const;

  void addSearchDirectory(const std::string &dir);
  const std::vector<std::string> &searchDirectories() const {
    return m_searchDirectories;
  }

  void addComponentRoot(const std::string &componentRoot);
  void addComponents(const ComponentRegistry &registry);
  const std::vector<std::string> &componentRoots() const {
    return m_componentRoots;
  }
  void setAllowHardwareOverride(bool allow) {
    m_allowHardwareOverride = allow;
  }

  // GPIO planning & validation ---------------------------------------------
  static std::vector<GpioError>
  checkGpioPins(const ResolvedHardware &hardware,
                const std::vector<GpioPinConfig> &pins);
  static std::optional<PinAccess>
  resolvePinAccess(const ResolvedHardware &hardware, const GpioPinConfig &pin);
  static std::vector<RegisterWrite>
  pinSetupWrites(const ResolvedHardware &hardware,
                 const std::vector<GpioPinConfig> &pins);

  // I2C validation ---------------------------------------------------------
  static std::vector<GpioError>
  checkI2c(const ResolvedHardware &hardware,
           const std::vector<I2cDeviceConfig> &extraDevices = {},
           const std::vector<GpioPinConfig> &gpioPins = {});

private:
  std::string m_strideroot;
  std::vector<std::string> m_searchDirectories;
  std::vector<std::string> m_componentRoots;
  bool m_allowHardwareOverride = false;
};

} // namespace strd

#endif // STRIDE_HARDWARERESOLVER_HPP
