/*
 * Copyright (c) 2026, A64Core Contributors. All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>

static constexpr uint32_t kTlmmMaxGpios      = 230u;
static constexpr uint32_t kTlmmPinStride     = 0x1000u;
static constexpr uint32_t kTlmmCtlOff        = 0x0000u;
static constexpr uint32_t kTlmmIoOff         = 0x0004u;
static constexpr uint32_t kTlmmIntrCfgOff    = 0x0008u;
static constexpr uint32_t kTlmmIntrStatusOff = 0x000Cu;

// GPIO_CFG bitfields (Qualcomm TLMM pinctrl)
static constexpr uint32_t kCtlPullMask  = 0x3u;
static constexpr uint32_t kCtlFuncShift = 2u;
static constexpr uint32_t kCtlFuncMask  = (0xFu << 2);
static constexpr uint32_t kCtlDrvShift  = 6u;
static constexpr uint32_t kCtlDrvMask   = (0x7u << 6);
static constexpr uint32_t kCtlOeBit     = (1u << 9);

// GPIO_IN_OUT bitfields
static constexpr uint32_t kIoInBit  = (1u << 0);
static constexpr uint32_t kIoOutBit = (1u << 1);

// GPIO_INTR_CFG bitfields
static constexpr uint32_t kIntrEnableBit = (1u << 0);
static constexpr uint32_t kIntrPolBit    = (1u << 1);
static constexpr uint32_t kIntrDetShift  = 2u;
static constexpr uint32_t kIntrDetMask   = (0x3u << 2);
static constexpr uint32_t kIntrRawEnBit  = (1u << 4);
static constexpr uint32_t kIntrTgtShift  = 5u;
static constexpr uint32_t kIntrTgtMask   = (0x7u << 5);
static constexpr uint32_t kIntrTgtKpss   = 3u;

// Trigger types for AcGpioRegisterIrq
static constexpr uint32_t kAcGpioIrqLevelHigh   = 1u;
static constexpr uint32_t kAcGpioIrqLevelLow    = 2u;
static constexpr uint32_t kAcGpioIrqEdgeRising  = 3u;
static constexpr uint32_t kAcGpioIrqEdgeFalling = 4u;
static constexpr uint32_t kAcGpioIrqEdgeBoth    = 5u;

typedef void (*AcGpioIrqCallback) (void *context, uint32_t pin);

struct AcGpioIrqSlot {
  AcGpioIrqCallback handler;
  void             *context;
  uint32_t          triggerType;
  bool              enabled;
};

static bool
IsReservedPin (uint32_t pin)
{
  // TrustZone-protected reserved GPIO ranges on SC8280XP platforms
  // (<70 2>, <74 6>, <83 4>, <125 2>, <128 2>, <154 4>)
  if ((pin >= 70u && pin <= 71u) || (pin >= 74u && pin <= 79u) || (pin >= 83u && pin <= 86u) ||
      (pin >= 125u && pin <= 126u) || (pin >= 128u && pin <= 129u) || (pin >= 154u && pin <= 157u)) {
    return true;
  }
  return false;
}

class AcQcomGpio : public IOService {
OSDeclareDefaultStructors (AcQcomGpio)

  public : virtual bool start (IOService *provider) override;
  virtual void     stop (IOService *provider) override;
  virtual void     free () override;
  virtual IOReturn callPlatformFunction (const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                         void *param3, void *param4) override;

private:
  IOMemoryMap            *mMap                  = nullptr;
  volatile uint8_t       *mBase                 = nullptr;
  uint64_t                mMapLen               = 0;
  IOLock                 *mLock                 = nullptr;
  IOWorkLoop             *mWorkLoop             = nullptr;
  IOInterruptEventSource *mIrqSrc               = nullptr;
  uint64_t                mEnabled[4]           = {};
  AcGpioIrqSlot           mSlots[kTlmmMaxGpios] = {};
  uint32_t                mIrqCount             = 0;

  const OSSymbol *mCfgPinSym = nullptr;
  const OSSymbol *mSetOutSym = nullptr;
  const OSSymbol *mGetInSym  = nullptr;
  const OSSymbol *mRegIrqSym = nullptr;
  const OSSymbol *mEnIrqSym  = nullptr;

  bool validPin (uint32_t pin) const
  {
    if ((mBase == nullptr) || (pin >= kTlmmMaxGpios) || IsReservedPin (pin)) {
      return false;
    }
    return ((uint64_t)(pin + 1u) * (uint64_t)kTlmmPinStride) <= mMapLen;
  }

  uint32_t rd32 (uint32_t off) const
  {
    return *(volatile uint32_t *)(mBase + off);
  }
  void wr32 (uint32_t off, uint32_t val)
  {
    *(volatile uint32_t *)(mBase + off) = val;
    __asm__ volatile ("dsb sy" ::: "memory");
  }

  IOReturn    configPin (uint32_t pin, uint32_t func, uint32_t pull, uint32_t drvMa);
  IOReturn    setOutput (uint32_t pin, uint32_t value);
  IOReturn    getInput (uint32_t pin, uint32_t *outVal);
  IOReturn    registerPinIrq (uint32_t pin, uint32_t triggerType, AcGpioIrqCallback cb, void *ctx);
  IOReturn    enablePinIrq (uint32_t pin, bool enable);
  void        handleSummaryIrq ();
  static void summaryIrqAction (OSObject *owner, IOInterruptEventSource *src, int count);
};

OSDefineMetaClassAndStructors (AcQcomGpio, IOService)

  IOReturn AcQcomGpio::configPin (uint32_t pin, uint32_t func, uint32_t pull, uint32_t drvMa)
{
  if (!validPin (pin) || (func > 15u) || (pull > 3u)) {
    return kIOReturnBadArgument;
  }

  uint32_t drvReg = 0u;
  if (drvMa >= 2u) {
    drvReg = (drvMa / 2u) - 1u;
    if (drvReg > 7u) {
      drvReg = 7u;
    }
  }

  uint32_t ctlOff = pin * kTlmmPinStride + kTlmmCtlOff;
  IOLockLock (mLock);
  uint32_t oldVal = rd32 (ctlOff);
  uint32_t newVal = (oldVal & ~(kCtlPullMask | kCtlFuncMask | kCtlDrvMask | kCtlOeBit)) | (pull & kCtlPullMask) |
                    ((func << kCtlFuncShift) & kCtlFuncMask) | ((drvReg << kCtlDrvShift) & kCtlDrvMask);
  wr32 (ctlOff, newVal);
  uint32_t rb = rd32 (ctlOff);
  IOLockUnlock (mLock);

  IOLog ("AcQcomGpio: pin %u cfg 0x%08x -> 0x%08x (func=%u pull=%u drv=%umA)\n", pin, oldVal, rb, func, pull,
         (drvReg + 1u) * 2u);
  return kIOReturnSuccess;
}

IOReturn
AcQcomGpio::setOutput (uint32_t pin, uint32_t value)
{
  if (!validPin (pin)) {
    return kIOReturnBadArgument;
  }

  uint32_t ctlOff = pin * kTlmmPinStride + kTlmmCtlOff;
  uint32_t ioOff  = pin * kTlmmPinStride + kTlmmIoOff;

  IOLockLock (mLock);
  uint32_t ioVal = rd32 (ioOff);
  if (value != 0u) {
    ioVal |= kIoOutBit;
  } else {
    ioVal &= ~kIoOutBit;
  }
  wr32 (ioOff, ioVal);

  uint32_t ctlVal = rd32 (ctlOff);
  ctlVal          = (ctlVal & ~kCtlFuncMask) | kCtlOeBit;
  wr32 (ctlOff, ctlVal);
  IOLockUnlock (mLock);

  return kIOReturnSuccess;
}

IOReturn
AcQcomGpio::getInput (uint32_t pin, uint32_t *outVal)
{
  if (!validPin (pin) || (outVal == nullptr)) {
    return kIOReturnBadArgument;
  }

  uint32_t ioOff = pin * kTlmmPinStride + kTlmmIoOff;
  *outVal        = (rd32 (ioOff) & kIoInBit) ? 1u : 0u;
  return kIOReturnSuccess;
}

IOReturn
AcQcomGpio::registerPinIrq (uint32_t pin, uint32_t triggerType, AcGpioIrqCallback cb, void *ctx)
{
  if (!validPin (pin) || (triggerType < kAcGpioIrqLevelHigh) || (triggerType > kAcGpioIrqEdgeBoth)) {
    return kIOReturnBadArgument;
  }

  uint32_t cfgOff = pin * kTlmmPinStride + kTlmmIntrCfgOff;
  uint32_t stsOff = pin * kTlmmPinStride + kTlmmIntrStatusOff;

  IOLockLock (mLock);

  // Route to KPSS (Apps CPU, value 3) and configure detection/polarity with IRQ masked initially
  uint32_t val = rd32 (cfgOff);
  val &= ~(kIntrEnableBit | kIntrPolBit | kIntrDetMask | kIntrTgtMask);
  val |= (kIntrTgtKpss << kIntrTgtShift) | kIntrRawEnBit;

  switch (triggerType) {
    case kAcGpioIrqLevelLow:
      break;
    case kAcGpioIrqLevelHigh:
      val |= kIntrPolBit;
      break;
    case kAcGpioIrqEdgeRising:
      val |= (1u << kIntrDetShift) | kIntrPolBit;
      break;
    case kAcGpioIrqEdgeFalling:
      val |= (2u << kIntrDetShift) | kIntrPolBit;
      break;
    case kAcGpioIrqEdgeBoth:
      val |= (3u << kIntrDetShift) | kIntrPolBit;
      break;
    default:
      break;
  }

  wr32 (cfgOff, val);
  wr32 (stsOff, 0u); // Ack any stale latched status (intr_ack_high = 0)

  mSlots[pin].handler     = cb;
  mSlots[pin].context     = ctx;
  mSlots[pin].triggerType = triggerType;
  mSlots[pin].enabled     = false;
  mEnabled[pin >> 6] &= ~(1ULL << (pin & 63u));

  IOLockUnlock (mLock);
  IOLog ("AcQcomGpio: registered IRQ pin=%u trigger=%u icfg=0x%08x\n", pin, triggerType, rd32 (cfgOff));
  return kIOReturnSuccess;
}

IOReturn
AcQcomGpio::enablePinIrq (uint32_t pin, bool enable)
{
  if (!validPin (pin)) {
    return kIOReturnBadArgument;
  }

  uint32_t cfgOff = pin * kTlmmPinStride + kTlmmIntrCfgOff;
  uint32_t stsOff = pin * kTlmmPinStride + kTlmmIntrStatusOff;

  IOLockLock (mLock);
  uint32_t val = rd32 (cfgOff);
  if (enable) {
    mSlots[pin].enabled = true;
    mEnabled[pin >> 6] |= (1ULL << (pin & 63u));
    wr32 (stsOff, 0u);
    val |= kIntrRawEnBit | kIntrEnableBit;
    wr32 (cfgOff, val);
  } else {
    mSlots[pin].enabled = false;
    mEnabled[pin >> 6] &= ~(1ULL << (pin & 63u));
    val &= ~kIntrEnableBit;
    wr32 (cfgOff, val);
    wr32 (stsOff, 0u);
  }
  IOLockUnlock (mLock);

  return kIOReturnSuccess;
}

void
AcQcomGpio::handleSummaryIrq ()
{
  mIrqCount++;

  for (uint32_t w = 0; w < 4u; w++) {
    IOLockLock (mLock);
    uint64_t mask = mEnabled[w];
    IOLockUnlock (mLock);

    while (mask != 0ULL) {
      uint32_t bit = (uint32_t)__builtin_ctzll (mask);
      mask &= ~(1ULL << bit);
      uint32_t pin = (w << 6) + bit;
      if (!validPin (pin)) {
        continue;
      }

      uint32_t stsOff = pin * kTlmmPinStride + kTlmmIntrStatusOff;
      if ((rd32 (stsOff) & 1u) == 0u) {
        continue;
      }

      IOLockLock (mLock);
      AcGpioIrqSlot slot    = mSlots[pin];
      bool          isLevel = (slot.triggerType == kAcGpioIrqLevelHigh) || (slot.triggerType == kAcGpioIrqLevelLow);
      uint32_t      cfgOff  = pin * kTlmmPinStride + kTlmmIntrCfgOff;
      if (isLevel) {
        // Mask level-triggered pin while handler runs to prevent re-entry storm
        wr32 (cfgOff, rd32 (cfgOff) & ~kIntrEnableBit);
      }
      wr32 (stsOff, 0u);
      IOLockUnlock (mLock);

      if (slot.handler != nullptr) {
        slot.handler (slot.context, pin);
      }

      if (isLevel) {
        IOLockLock (mLock);
        if (mSlots[pin].enabled) {
          wr32 (stsOff, 0u);
          wr32 (cfgOff, rd32 (cfgOff) | kIntrEnableBit);
        }
        IOLockUnlock (mLock);
      }
    }
  }
}

void
AcQcomGpio::summaryIrqAction (OSObject *owner, IOInterruptEventSource *src, int count)
{
  (void)src;
  (void)count;
  if (AcQcomGpio *self = OSDynamicCast (AcQcomGpio, owner)) {
    self->handleSummaryIrq ();
  }
}

bool
AcQcomGpio::start (IOService *provider)
{
  if (!IOService::start (provider)) {
    return false;
  }

  mLock      = IOLockAlloc ();
  mCfgPinSym = OSSymbol::withCString ("AcGpioConfigPin");
  mSetOutSym = OSSymbol::withCString ("AcGpioSetOutput");
  mGetInSym  = OSSymbol::withCString ("AcGpioGetInput");
  mRegIrqSym = OSSymbol::withCString ("AcGpioRegisterIrq");
  mEnIrqSym  = OSSymbol::withCString ("AcGpioEnableIrq");
  if ((mLock == nullptr) || (mCfgPinSym == nullptr) || (mSetOutSym == nullptr) || (mGetInSym == nullptr) ||
      (mRegIrqSym == nullptr) || (mEnIrqSym == nullptr)) {
    return false;
  }

  mMap = provider->mapDeviceMemoryWithIndex (0);
  if (mMap == nullptr) {
    IOLog ("AcQcomGpio: failed to map TLMM MMIO\n");
    return false;
  }

  mBase   = (volatile uint8_t *)mMap->getVirtualAddress ();
  mMapLen = (uint64_t)mMap->getLength ();
  IOLog ("AcQcomGpio: TLMM mapped len=0x%llx\n", (unsigned long long)mMapLen);

  // Attach TLMM summary IRQ if present in provider ADT
  mWorkLoop = IOWorkLoop::workLoop ();
  if (mWorkLoop != nullptr) {
    mIrqSrc = IOInterruptEventSource::interruptEventSource (this, &AcQcomGpio::summaryIrqAction, provider, 0);
    if (mIrqSrc != nullptr) {
      if (mWorkLoop->addEventSource (mIrqSrc) == kIOReturnSuccess) {
        mIrqSrc->enable ();
        IOLog ("AcQcomGpio: TLMM summary IRQ enabled\n");
      } else {
        mIrqSrc->release ();
        mIrqSrc = nullptr;
      }
    }
  }

  registerService ();
  return true;
}

IOReturn
AcQcomGpio::callPlatformFunction (const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                  void *param3, void *param4)
{
  if (functionName != nullptr) {
    if (functionName == mCfgPinSym) {
      return configPin ((uint32_t)(uintptr_t)param1, (uint32_t)(uintptr_t)param2, (uint32_t)(uintptr_t)param3,
                        (uint32_t)(uintptr_t)param4);
    }
    if (functionName == mSetOutSym) {
      return setOutput ((uint32_t)(uintptr_t)param1, (uint32_t)(uintptr_t)param2);
    }
    if (functionName == mGetInSym) {
      return getInput ((uint32_t)(uintptr_t)param1, (uint32_t *)param2);
    }
    if (functionName == mRegIrqSym) {
      return registerPinIrq ((uint32_t)(uintptr_t)param1, (uint32_t)(uintptr_t)param2, (AcGpioIrqCallback)param3,
                             param4);
    }
    if (functionName == mEnIrqSym) {
      return enablePinIrq ((uint32_t)(uintptr_t)param1, ((uintptr_t)param2) != 0u);
    }
  }

  return IOService::callPlatformFunction (functionName, waitForFunction, param1, param2, param3, param4);
}

void
AcQcomGpio::stop (IOService *provider)
{
  if (mIrqSrc != nullptr) {
    mIrqSrc->disable ();
    if (mWorkLoop != nullptr) {
      mWorkLoop->removeEventSource (mIrqSrc);
    }
    mIrqSrc->release ();
    mIrqSrc = nullptr;
  }
  IOService::stop (provider);
}

void
AcQcomGpio::free ()
{
  if (mWorkLoop != nullptr) {
    mWorkLoop->release ();
    mWorkLoop = nullptr;
  }
  if (mMap != nullptr) {
    mMap->release ();
    mMap = nullptr;
  }
  if (mCfgPinSym != nullptr) {
    mCfgPinSym->release ();
    mCfgPinSym = nullptr;
  }
  if (mSetOutSym != nullptr) {
    mSetOutSym->release ();
    mSetOutSym = nullptr;
  }
  if (mGetInSym != nullptr) {
    mGetInSym->release ();
    mGetInSym = nullptr;
  }
  if (mRegIrqSym != nullptr) {
    mRegIrqSym->release ();
    mRegIrqSym = nullptr;
  }
  if (mEnIrqSym != nullptr) {
    mEnIrqSym->release ();
    mEnIrqSym = nullptr;
  }
  if (mLock != nullptr) {
    IOLockFree (mLock);
    mLock = nullptr;
  }
  IOService::free ();
}
