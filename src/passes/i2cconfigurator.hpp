/*
    Stride is licensed under the terms of the GNU Affero General Public License
   version 3.

    Copyright (C) 2022-2026 Andres Cabrera
    All rights reserved.
*/

#ifndef I2CCONFIGURATOR_HPP
#define I2CCONFIGURATOR_HPP

#include "platforminitializer.hpp"
#include "resolvercontext.hpp"

namespace strd {

class I2cConfigurator {
public:
  I2cConfigurator(ResolverContext &ctx, PlatformInitializer &platformInit)
      : m_ctx(ctx), m_platformInit(platformInit) {}

  void processI2c();
  void lowerDeviceEntities();

private:
  ResolverContext &m_ctx;
  PlatformInitializer &m_platformInit;
};

} // namespace strd

#endif // I2CCONFIGURATOR_HPP
