//
//  EmeraldSDHC.cpp
//  EmeraldSDHC SD host controller driver
//
//  Copyright © 2021-2023 Goldfish64. All rights reserved.
//

#include "EmeraldSDHC.hpp"
#include "EmeraldSDHCSlot.hpp"

#include <IOKit/IORegistryEntry.h>
#include <IOKit/acpi/IOACPITypes.h>

OSDefineMetaClassAndStructors(EmeraldSDHC, super);

bool EmeraldSDHC::start(IOService *provider) {
  IOReturn status;
  bool     result = false;

  EMCheckDebugArgs();
  EMSYSLOG("Initializing EmeraldSDHC");

  if (!super::start(provider)) {
    EMSYSLOG("Superclass failed to start");
    return false;
  }

  do {
    //
    // Get IOPCIDevice or IOACPIPlatformDevice provider.
    //
    if (!OSDynamicCast(IOACPIPlatformDevice, provider) && !OSDynamicCast(IOPCIDevice, provider)) {
      EMSYSLOG("Provider is not IOPCIDevice or IOACPIPlatformDevice");
      break;
    }
    _device = provider;
    _device->retain();

    //
    // Set up PCI-based controllers.
    //
    IOPCIDevice *pciDevice = OSDynamicCast(IOPCIDevice, provider);
    if (pciDevice != nullptr) {
      UInt32 pciId = pciDevice->configRead32((UInt8)0x00);
      EMSYSLOG("PCI device %04X:%04X, revision 0x%02X, command 0x%04X", pciId & 0xFFFF, pciId >> 16,
               pciDevice->configRead16((UInt8)0x08) & 0xFF, pciDevice->configRead16((UInt8)0x04));

      //
      // Intel 100 Series / Sunrise Point PCH eMMC controllers (8086:9D2B).
      // The eMMC is soldered on the board and does not report card-detect state.
      //
      if (pciId == 0x9D2B8086) {
        _forceCardPresent = true;
        EMSYSLOG("Detected Intel eMMC controller, assuming card is always present");
      }

      //
      // Power the device on through ACPI if the parent ACPI device has a _PS0 method.
      // On Intel eMMC controllers this disables power gating and sets PCI D0.
      //
            //
      // Power the device on through ACPI _PS0. The ACPI device for this PCI
      // function is not an ancestor in the IORegistry, so look it up by the
      // PCI device's acpi-path property (e.g. IOACPIPlane:/_SB/PCI0@0/PEMC@1e0004).
      //
      IOACPIPlatformDevice *acpiDevice = nullptr;
      OSString *acpiPathStr = OSDynamicCast(OSString, pciDevice->getProperty("acpi-path"));
      const char *acpiPath = acpiPathStr != nullptr ? acpiPathStr->getCStringNoCopy()
                                                     : "IOACPIPlane:/_SB/PCI0@0/PEMC@1e0004";
      IORegistryEntry *acpiEntry = IORegistryEntry::fromPath(acpiPath, gIOACPIPlane);
      acpiDevice = OSDynamicCast(IOACPIPlatformDevice, acpiEntry);
      if (acpiDevice != nullptr) {
        IOReturn psStatus = acpiDevice->evaluateObject("_PS0");
        EMSYSLOG("ACPI _PS0 on %s (%s) result 0x%X", acpiDevice->getName(), acpiPath, psStatus);
        IOSleep(50);
        acpiDevice->release();
      } else {
        EMSYSLOG("No ACPI device found at %s", acpiPath);
        // Fall back to walking the provider chain.
        IOService *acpiCandidate = pciDevice->getProvider();
        while (acpiCandidate != nullptr) {
          IOACPIPlatformDevice *candidate = OSDynamicCast(IOACPIPlatformDevice, acpiCandidate);
          if (candidate != nullptr) {
            IOReturn psStatus = candidate->evaluateObject("_PS0");
            EMSYSLOG("ACPI _PS0 (fallback) on %s result 0x%X", candidate->getName(), psStatus);
            IOSleep(50);
            break;
          }
          acpiCandidate = acpiCandidate->getProvider();
        }
      }

      pciDevice->setMemoryEnable(true);
      pciDevice->setBusMasterEnable(true);
      EMSYSLOG("PCI command after enable: 0x%04X", pciDevice->configRead16((UInt8)0x04));
      EMSYSLOG("PCI BAR0: 0x%08X, device memory count: %u",
               pciDevice->configRead32((UInt8)0x10), (unsigned)pciDevice->getDeviceMemoryCount());
    }

    //
    // Create work loop and interrupt source.
    //
    _workLoop = IOWorkLoop::workLoop();
    if (_workLoop == nullptr) {
      EMSYSLOG("Failed to create work loop");
      break;
    }

        _intEventSource = IOInterruptEventSource::interruptEventSource(this,
                                                                   OSMemberFunctionCast(IOInterruptEventAction, this, &EmeraldSDHC::handleInterrupt),
                                                                   pciDevice, 0);
    if (_intEventSource == nullptr) {
      EMSYSLOG("No hardware interrupt available; using polled interrupt mode");
      _intEventSource = IOInterruptEventSource::interruptEventSource(this,
                                                                   OSMemberFunctionCast(IOInterruptEventAction, this, &EmeraldSDHC::handleInterrupt),
                                                                   nullptr, 0);
      _pollingInterrupts = (_intEventSource != nullptr);
    } else {
      EMSYSLOG("Hardware interrupt event source created");
    }
    if (_intEventSource == nullptr) {
      EMSYSLOG("Failed to create interrupt event source");
      break;
    }
    status = _workLoop->addEventSource(_intEventSource);
    if (status != kIOReturnSuccess) {
      EMSYSLOG("Failed to add interrupt event source to work loop with status 0x%X", status);
      break;
    }
    _intEventSource->enable();
    setProperty("PolledInterrupts", _pollingInterrupts ? kOSBooleanTrue : kOSBooleanFalse);

    if (_pollingInterrupts) {
      _pollTimer = IOTimerEventSource::timerEventSource(this,
                                                       OSMemberFunctionCast(IOTimerEventSource::Action, this, &EmeraldSDHC::pollInterrupts));
      if (_pollTimer != nullptr) {
        status = _workLoop->addEventSource(_pollTimer);
        if (status == kIOReturnSuccess) {
          EMSYSLOG("Polled interrupt timer ready");
        } else {
          EMSYSLOG("Failed to add poll timer with status 0x%X", status);
        }
      }
    }

    //
    // Probe card slots.
    //
    if (!probeCardSlots()) {
      EMSYSLOG("Failed to probe card slots");
      break;
    }

    result = true;
    EMDBGLOG("Initialized EmeraldSDHC");
  } while (false);

  if (!result) {
    stop(provider);
  }
  return result;
}

void EmeraldSDHC::stop(IOService *provider) {
  _pollActive = false;
  if (_pollTimer != nullptr) {
    _pollTimer->cancelTimeout();
    if (_workLoop != nullptr) {
      _workLoop->removeEventSource(_pollTimer);
    }
    OSSafeReleaseNULL(_pollTimer);
  }
  if (_intEventSource != nullptr) {
    _workLoop->removeEventSource(_intEventSource);
    OSSafeReleaseNULL(_intEventSource);
  }

  OSSafeReleaseNULL(_workLoop);
  IOPCIDevice *pciDevice = OSDynamicCast(IOPCIDevice, _device);
  OSSafeReleaseNULL(pciDevice);
}

IOWorkLoop* EmeraldSDHC::getWorkLoop() const {
  return _workLoop;
}

void EmeraldSDHC::handleInterrupt(OSObject *owner, IOInterruptEventSource *src, int intCount) {
  _hwIntCount++;

  //
  // TODO: handle multiple slots.
  //
  if (_cardSlotActions[0] != nullptr) {
    _cardSlotActions[0](_cardSlotTargets[0]);
  }
}

void EmeraldSDHC::setInterruptPollingActive(bool active) {
  if (_pollTimer == nullptr || _pollActive == active) {
    return;
  }
  _pollActive = active;
  if (active) {
    _pollTimer->setTimeoutMS(1);
  } else {
    _pollTimer->cancelTimeout();
  }
}

void EmeraldSDHC::pollInterruptsNow() {
  //
  // Start polling right after a command is sent, without waiting for the first
  // 1 ms timer tick.  Called on the work loop thread from startNextCommand.
  //
  //
  // If already inside the poll loop (a completion started the next command),
  // return and let that loop pick up the new command.  This keeps the stack
  // depth constant for long command chains.
  //
  if (_pollingInterrupts && _pollActive && !_inPollLoop) {
    pollInterrupts(nullptr);
  }
}

void EmeraldSDHC::pollInterrupts(IOTimerEventSource *sender) {
  if (!_pollActive) {
    return;
  }

  //
  // Polled interrupt mode: there is no hardware interrupt, so wait for the
  // controller status in a tight loop (10 us steps) instead of waking up from
  // the 1 ms timer for every completion.  A timer wakeup costs 1-2 ms per
  // command, which makes small (4 KB) random I/O very slow.
  // The loop exits as soon as the completed command deactivates polling.
  // It is bounded so the work loop can still run other event sources
  // (command timeouts, statistics) when the card is busy for a long time.
  //
  const int kPollLoops = 20000; // up to about 200 ms per pass
  _inPollLoop = true;
  for (int i = 0; i < kPollLoops && _pollActive; i++) {
    if (_cardSlotBaseMemory[0] != nullptr) {
      volatile UInt16 *statusReg = (volatile UInt16 *)((volatile UInt8 *)_cardSlotBaseMemory[0] + kSDHCRegNormalIntStatus);
      if (*statusReg != 0) {
        _pollIntCount++;
        handleInterrupt(this, _intEventSource, 0);
      }
    }
    if (_pollActive) {
      IODelay(10);
    }
  }
  _inPollLoop = false;

  // A command is still pending, check again after a short timer delay.
  if (_pollActive && _pollTimer != nullptr) {
    _pollTimer->setTimeoutMS(1);
  }
}

bool EmeraldSDHC::probeCardSlots() {
  bool         result;
  OSDictionary *cardSlotDict;
  OSNumber     *cardSlotNumber;

  //
  // Get number of active card slots.
  // Each card slot will have exactly one BAR on the PCI device, for a maximum of 6.
  //
  _cardSlotCount = _device->getDeviceMemoryCount();
  if (_cardSlotCount > kSDHCMaximumSlotCount) {
    EMSYSLOG("More than %u card slots are present, limiting to %u", kSDHCMaximumSlotCount, kSDHCMaximumSlotCount);
    _cardSlotCount = kSDHCMaximumSlotCount;
  } else if (_cardSlotCount == 0) {
    EMSYSLOG("No card slots are present on SD host controller");
    return false;
  }
  EMDBGLOG("Detected %u card slot(s) on SD host controller", _cardSlotCount);

  bzero(_cardSlotMemoryMaps, sizeof (_cardSlotMemoryMaps));
  bzero(_cardSlotBaseMemory, sizeof (_cardSlotBaseMemory));
  bzero(_cardSlotNubs, sizeof (_cardSlotNubs));
  bzero(_cardSlotTargets, sizeof (_cardSlotTargets));
  bzero(_cardSlotActions, sizeof (_cardSlotActions));

  //
  // Populate information for each card slot and create nubs.
  //
  // Card slot is zero-based for array, but one-based for slot IDs.
  // macOS uses one-based for its slot IDs in AppleSDXC and device path building.
  //
  for (int slot = 0; slot < _cardSlotCount; slot++) {
    //
    // Map memory for card slot.
    //
    _cardSlotMemoryMaps[slot] = _device->mapDeviceMemoryWithIndex(slot);
    if (_cardSlotMemoryMaps[slot] == nullptr) {
      EMSYSLOG("Failed to get memory map for card slot %u", slot + 1);
      return false;
    }
    _cardSlotBaseMemory[slot] = (volatile void *) _cardSlotMemoryMaps[slot]->getVirtualAddress();

    //
    // Allocate card slot nub.
    //
    _cardSlotNubs[slot] = OSTypeAlloc(EmeraldSDHCSlot);
    if (_cardSlotNubs[slot] == nullptr) {
      EMSYSLOG("Failed to allocate nub for card slot %u", slot + 1);
      return false;
    }

    //
    // Add slot number property.
    //
    cardSlotNumber = OSNumber::withNumber(slot + 1, 8);
    if (cardSlotNumber == nullptr) {
      EMSYSLOG("Failed to allocate slot number property for card slot %u", slot + 1);
      return false;
    }

    cardSlotDict = OSDictionary::withCapacity(1);
    if (cardSlotDict == nullptr) {
      EMSYSLOG("Failed to allocate dictionary for card slot %u", slot + 1);
      cardSlotNumber->release();
      return false;
    }

    result = cardSlotDict->setObject(kSDACardSlotNumberKey, cardSlotNumber);
    cardSlotNumber->release();
    if (!result) {
      EMSYSLOG("Failed to add dictionary property for card slot %u", slot + 1);
      cardSlotDict->release();
      return false;
    }

    //
    // Initialize and attach newly created nub.
    //
    result = _cardSlotNubs[slot]->init(cardSlotDict) && _cardSlotNubs[slot]->attach(this);
    cardSlotDict->release();

    if (!result) {
      EMSYSLOG("Failed to attach nub for card slot %u", slot + 1);
      OSSafeReleaseNULL(_cardSlotNubs[slot]);
      return false;
    }
  }

  return true;
}

void EmeraldSDHC::registerCardSlotInterrupt(UInt8 slot, OSObject *target, EmeraldSDHCSlotInterruptAction action) {
  //
  // Register interrupt handler for slot.
  //
  _cardSlotTargets[slot - 1] = target;
  _cardSlotActions[slot - 1] = action;
}
