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

#ifndef RESOURCERESOLVER_HPP
#define RESOURCERESOLVER_HPP

#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "stride/parser/declarationnode.h"
#include "stride/parser/streamnode.h"

namespace strd {

// What a program uses of its framework's resources: which domains are
// active (something runs in them), what each one holds (its resources and
// their dependsOn, transitively), which domains claim each resource, and
// what that brings into a build (drivers, native libraries, runtime
// sources). CodeValidator::findResourceErrors checks the plan for conflicts;
// builders use it to decide what to compile and link.
struct ResourcePlan {
  // Every domain, resource, device and gpioPin of the program
  std::map<std::string, std::shared_ptr<DeclarationNode>> domains;
  std::vector<std::string> domainOrder; // program order
  std::map<std::string, std::shared_ptr<DeclarationNode>> resources;
  std::vector<std::shared_ptr<DeclarationNode>> devices;
  std::vector<std::shared_ptr<DeclarationNode>> gpioPins;
  // A pin function's peripheral (name of the declaration -> "Usart2")
  std::map<std::string, std::string> pinFunctionPeripherals;

  // Domains something runs in, with their parents and subdomains
  std::set<std::string> activeDomainSet;
  std::vector<std::string> activeDomains; // program order
  // Resources each active domain holds
  std::map<std::string, std::set<std::string>> effectiveResources;
  // Domains that require each resource directly, in order
  std::map<std::string, std::vector<std::pair<std::string, ASTNode>>>
      resourceClaims;

  // A domainResource a resource depends on that the domain is not given
  struct MissingDomainResource {
    ASTNode at;
    std::vector<std::string> tokens; // resource, domainResource, domain
  };
  std::vector<MissingDomainResource> missingDomainResources;

  // What the active domains bring into a build
  std::map<std::string, std::string> drivers; // active domain -> driver
  std::set<std::string> activeResources;      // held by some active domain
  // nativeDependency declarations of the active resources, without repeats
  std::vector<std::shared_ptr<DeclarationNode>> nativeDependencies;
  // runtimeSources of the active resources (paths in the framework)
  std::vector<std::string> runtimeSources;

  // A nativeDependency, read
  struct NativeDependency {
    std::string name;
    std::string packageVersion;
    std::string url;
    std::string sha256;
    std::string cmakeTarget;
    std::vector<std::string> cmakeOptions; // NAME=VALUE
    std::string license;
    std::string homepage;
  };
  std::vector<NativeDependency> natives() const;

  // A resourceConfiguration with runtime: on, of a resource a domain holds:
  // what DomainConfigure can change while the program runs
  struct RuntimeSetting {
    std::string name; // the resourceConfiguration's, e.g. _AudioDeviceRate
    std::string resource;
    std::string label;        // its name property
    double defaultValue = 0;  // NaN when it has none
    double minimum = 0;       // NaN when it has none
    double maximum = 0;       // NaN when it has none
    std::vector<double> possibleValues;
    // The value the domain starts with: defaultValue, or what a
    // domainSettings gives it (given)
    double value = 0;
    bool given = false;
  };
  // Active domain -> its runtime settings, in resource order
  std::map<std::string, std::vector<RuntimeSetting>> runtimeSettings;

  // Every resourceConfiguration of the program, by name
  std::map<std::string, std::shared_ptr<DeclarationNode>> settingDecls;
  // Active domain -> the names of all its settings (runtime or not), in
  // resource order
  std::map<std::string, std::vector<std::string>> domainSettings;

  // An item of a domainSettings' options: a value for one of the
  // settings of a domain, or of a test's target
  struct SettingValue {
    std::string domain; // the domain the settings name, or the test's target
    std::string test;   // the functionTest the settings name as their domain
    std::string name;   // the setting, e.g. _AudioBufferSize; empty when the
                        // item names none
    std::string written; // the item as written, for messages
    // The option type that gives the value (configurationFlag,
    // configurationSwitch, configurationValue), or empty for an item that is
    // not an option (an error)
    std::string kind;
    ASTNode value; // the value given; none for a configurationFlag
    ASTNode where; // the item
    std::shared_ptr<DeclarationNode> at; // the domainSettings
  };
  std::vector<SettingValue> settingValues; // program order

  // The settings of a functionTest that a domainSettings names as its domain
  struct TestSettings {
    std::string domain; // the target
    // Resources the test requires, for their settings
    std::vector<std::pair<std::string, ASTNode>> resources;
    // The settings the test can give: those of the resources the target
    // holds, its own and those of the domains it runs inside, then those of
    // the resources the test requires
    std::vector<std::string> settings;
    // The values given that are on or off or a number, in order: setting
    // name, value (1 or 0 for a Switch). CodeValidator checks the rest
    std::vector<std::pair<std::string, double>> values;
  };
  // functionTest name -> its settings, for every test (resources, settings)
  // and the values domainSettings give it
  std::map<std::string, TestSettings> testSettings;

  // The domain a top-level stream runs in
  std::string streamDomain(const std::shared_ptr<StreamNode> &stream,
                           const ASTNode &tree) const;
  bool isActive(const std::string &domain) const {
    return activeDomainSet.count(domain) > 0;
  }
};

class ResourceResolver {
public:
  static ResourcePlan resolve(ASTNode tree);

  // The names in a declaration's list property (requiresResources,
  // dependsOn, ...), qualifiers stripped, without repeats
  static std::vector<std::string>
  resourceList(const std::shared_ptr<DeclarationNode> &decl,
               const std::string &propName);
  // ExecutionInterrupt, ExecutionThread or ExecutionHardware: the domain
  // runs apart from its parent and does not share its resources
  static bool isIsolatedDomain(const std::shared_ptr<DeclarationNode> &decl);
  static std::string stripQualifier(std::string name);
  // A String property's value, or empty
  static std::string stringProperty(const std::shared_ptr<DeclarationNode> &decl,
                                    const std::string &propName);
  // Whether an entity type declares a setting (resourceConfiguration, or
  // platformFlag, built on it) or gives one a value (configurationOption and
  // the types built on it)
  static bool isSettingType(const std::string &entityType);
  static bool isOptionType(const std::string &entityType);
  // The items of a domainSettings' options, without domain or test (the
  // setting each names, how, and the value it gives). Works before and after
  // the system turns resourceConfigurations into constants
  static std::vector<ResourcePlan::SettingValue>
  optionItems(const std::shared_ptr<DeclarationNode> &settings,
              const ASTNode &tree);
  // A resourceConfiguration whose type is Switch (on/off, 1/0 at run time)
  static bool isSwitchSetting(const std::shared_ptr<DeclarationNode> &config);
  // An Int or Real property's value, or NaN
  static double numberProperty(const std::shared_ptr<DeclarationNode> &decl,
                               const std::string &propName);
};

} // namespace strd

#endif // RESOURCERESOLVER_HPP
