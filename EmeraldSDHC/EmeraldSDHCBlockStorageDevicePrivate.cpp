//
//  EmeraldSDHCBlockStorageDevicePrivate.cpp
//  EmeraldSDHC card slot IOBlockStorageDevice implementation
//
//  Misc private functions
//
//  Copyright © 2021-2023 Goldfish64. All rights reserved.
//

#include "EmeraldSDHCBlockStorageDevice.hpp"

#include <IOKit/IOKitKeys.h>
#include <IOKit/scsi/IOSCSIProtocolInterface.h>
#include <IOKit/storage/IOBlockStorageDriver.h>
#include <IOKit/storage/IOStorage.h>

void EmeraldSDHCBlockStorageDevice::handleInterrupt() {
  UInt16 intStatus = _cardSlot->readReg16(kSDHCRegNormalIntStatus);
  if (intStatus == 0) {
    return;
  }

  UInt16 errStatus = _cardSlot->readReg16(kSDHCRegErrorIntStatus);
  EMIODBGLOG("Interrupt (slot bits 0x%X)! normal 0x%X error 0x%X",
             _cardSlot->readReg16(kSDHCRegHostControllerSlotIntStatus), intStatus, errStatus);

  //
  // Any error interrupt fails the current command immediately instead of
  // leaving it pending until the (possibly long) I/O timeout expires.
  //
  if ((intStatus & kSDHCRegNormalIntStatusErrorInterrupt) || errStatus != 0) {
    IOReturn result = kIOReturnIOError;
    if (errStatus & (kSDHCRegErrorIntStatusCommandTimeout | kSDHCRegErrorIntStatusDataTimeout)) {
      result = kIOReturnTimeout;
    }

    if (_currentCommand != nullptr) {
      abortCurrentCommand(result, true);
    } else {
      _cardSlot->writeReg16(kSDHCRegErrorIntStatus, 0xFFFF);
      _cardSlot->writeReg16(kSDHCRegNormalIntStatus, intStatus);
    }
    return;
  }

  _cardSlot->writeReg16(kSDHCRegNormalIntStatus, intStatus);

  //
  // Cancel I/O operations for card removal.
  //
  if (intStatus & kSDHCRegNormalIntStatusCardRemoval) {
    if (_currentCommand != nullptr) {
      _currentCommand->result = kIOReturnAborted;
      _currentCommand->state  = kEmeraldSDHCStateComplete;
    }
    flushCommandQueue();
  }

  //
  // Perform async I/O.
  //
  doAsyncIO(intStatus);

  //
  // Handle card insertion/removal on a separate thread.
  // Directly invoking from the interrupt handler will result in a deadlock.
  //
  if (intStatus & (kSDHCRegNormalIntStatusCardInsertion | kSDHCRegNormalIntStatusCardRemoval)) {
    thread_call_enter(_cardChangeThread);
  }
}

void EmeraldSDHCBlockStorageDevice::handleStatsTimer(IOTimerEventSource *sender) {
  if (_statCmds != 0) {
    UInt64 avgUs = _statLatencySumUs / _statCmds;
    EMSYSLOG("stats2s: cmds=%llu mb=%llu avg=%lluus max=%lluus >1ms=%llu >10ms=%llu >100ms=%llu err=%u rec=%u hw=%u poll=%u caps=%llX clk=%X hc1=%X",
             _statCmds, _statBytes >> 20, avgUs, _statLatencyMaxUs, _statSlow1ms, _statSlow10ms, _statSlow100ms,
             _statErrors, _statRecoveries, _cardSlot->getHWInterruptCount(), _cardSlot->getPollInterruptCount(),
             (unsigned long long)_cardSlot->getControllerCapabilities(), _cardSlot->readReg16(kSDHCRegClockControl),
             _cardSlot->readReg16(kSDHCRegHostControl1));

    _statCmds         = 0;
    _statBytes        = 0;
    _statLatencySumUs = 0;
    _statLatencyMaxUs = 0;
    _statSlow1ms      = 0;
    _statSlow10ms     = 0;
    _statSlow100ms    = 0;
  }
  if (_statsTimer != nullptr) {
    _statsTimer->setTimeoutMS(2000);
  }
}

void EmeraldSDHCBlockStorageDevice::handleIOTimeout(IOTimerEventSource *sender) {
  EMSYSLOG("Command timeout! error bits 0x%X, normal 0x%X, present state 0x%X",
           _cardSlot->readReg16(kSDHCRegErrorIntStatus), _cardSlot->readReg16(kSDHCRegNormalIntStatus),
           _cardSlot->readReg32(kSDHCRegPresentState));
  if (_currentCommand != nullptr) {
    abortCurrentCommand(kIOReturnTimeout, true);
  }
}

bool EmeraldSDHCBlockStorageDevice::initController() {
  EMSYSLOG("Initializing SD host controller version %s, caps 0x%llX, present 0x%X, HC1 0x%X, HC2 0x%X, clock 0x%X, power 0x%X",
           _cardSlot->getControllerVersionString(), _cardSlot->getControllerCapabilities(),
           _cardSlot->readReg32(kSDHCRegPresentState), _cardSlot->readReg16(kSDHCRegHostControl1),
           _cardSlot->readReg16(kSDHCRegHostControl2), _cardSlot->readReg16(kSDHCRegClockControl),
           _cardSlot->readReg8(kSDHCRegPowerControl));

  //
  // Completely reset controller.
  //
  if (!_cardSlot->resetController(kSDHCRegSoftwareResetAll)) {
    EMSYSLOG("Failed to reset controller");
    return false;
  }

  //
  // Set controller parameters.
  //
  _isCardSelected = false;

  //
  // Reset restores Host Control 1 to SDMA mode.  Re-apply the DMA mode that
  // prepareAsyncDataTransfer() uses (parseMMCExtendedCSD() runs before
  // switchMMCSpeed() during recovery).
  //
  _cardSlot->setControllerDMAMode(_hcTransferType);

  _cardSlot->writeReg8(kSDHCRegTimeoutControl, 0xE);
  _cardSlot->writeReg16(kSDHCRegNormalIntStatusEnable, -1);
  _cardSlot->writeReg16(kSDHCRegErrorIntStatusEnable, -1);
  _cardSlot->writeReg16(kSDHCRegNormalIntSignalEnable, -1);
  _cardSlot->writeReg16(kSDHCRegErrorIntSignalEnable, -1);
  // Disable preset values (broken on Intel eMMC).
  _cardSlot->writeReg16(kSDHCRegHostControl2, _cardSlot->readReg16(kSDHCRegHostControl2) & ~kSDHCRegHostControl2PresetValueEnable);
  _cardSlot->setControllerInsertionEvents(true);
  
  return true;
}

void EmeraldSDHCBlockStorageDevice::setStorageProperties() {
  //
  // Set storage properties.
  //
  // eMMC should always be present at startup and
  //   should never disappear during system operation.
  //
  setProperty(kSDAEmbeddedSlotKey, _isCardEmbedded);

  //
  // Advertise write barrier support.  doSynchronize() flushes the card cache, so
  // barriers are safe for file systems such as APFS.
  //
  OSDictionary *featuresDict = OSDictionary::withCapacity(1);
  if (featuresDict != nullptr) {
    featuresDict->setObject(kIOStorageFeatureBarrier, kOSBooleanTrue);
    setProperty(kIOStorageFeaturesKey, featuresDict);
    featuresDict->release();
  }

  //
  // Build Protocol Characteristics dictionary.
  //
  OSDictionary *protoDict = OSDictionary::withCapacity(2);
  if (protoDict == nullptr) {
    return;
  }

  OSString *physInterconnectString = OSString::withCString(kIOPropertyPhysicalInterconnectTypeSecureDigital);
  OSString *physLocationString = OSString::withCString(_isCardEmbedded ? kIOPropertyInternalKey : kIOPropertyExternalKey);
  if (physInterconnectString == nullptr || physLocationString == nullptr) {
    OSSafeReleaseNULL(physInterconnectString);
    OSSafeReleaseNULL(physLocationString);
    protoDict->release();
    return;
  }

  bool result = protoDict->setObject(kIOPropertyPhysicalInterconnectTypeKey, physInterconnectString)
    && protoDict->setObject(kIOPropertyPhysicalInterconnectLocationKey, physLocationString);
  physInterconnectString->release();
  physLocationString->release();
  if (!result) {
    protoDict->release();
    return;
  }

  setProperty(kIOPropertyProtocolCharacteristicsKey, protoDict);
  protoDict->release();

  //
  // Removable cards need the SD icon.
  //
  if (!_isCardEmbedded) {
    OSDictionary *iconDict = OSDictionary::withCapacity(2);
    if (iconDict == nullptr) {
      return;
    }

    OSString *iconCFBundleString = OSString::withCString("com.apple.iokit.IOSCSIArchitectureModelFamily");
    OSString *iconResourceString = OSString::withCString("SD.icns");
    if (iconCFBundleString == nullptr || iconResourceString == nullptr) {
      OSSafeReleaseNULL(iconCFBundleString);
      OSSafeReleaseNULL(iconResourceString);
      iconDict->release();
      return;
    }

    result = iconDict->setObject(kCFBundleIdentifierKey, iconCFBundleString)
      && iconDict->setObject(kIOBundleResourceFileKey, iconResourceString);
    iconCFBundleString->release();
    iconResourceString->release();
    if (!result) {
      iconDict->release();
      return;
    }

    setProperty(kIOMediaIconKey, iconDict);
    iconDict->release();
  }

  //
  // Populate Device Characteristics for embedded cards or removable cards.
  //
  OSDictionary *devDict = OSDictionary::withCapacity(5);
  if (devDict == nullptr) {
    return;
  }

  if (_isCardEmbedded) {
    OSString *serialNumberString = OSString::withCString(getAdditionalDeviceInfoString());
    OSString *vendorString = OSString::withCString(getVendorString());
    OSString *productString = OSString::withCString(getProductString());
    OSString *revisionString = OSString::withCString(getRevisionString());
    OSString *mediumTypeString = OSString::withCString(kIOPropertyMediumTypeSolidStateKey);
    if (serialNumberString == nullptr || vendorString == nullptr
        || productString == nullptr || revisionString == nullptr
        || mediumTypeString == nullptr) {
      OSSafeReleaseNULL(serialNumberString);
      OSSafeReleaseNULL(vendorString);
      OSSafeReleaseNULL(productString);
      OSSafeReleaseNULL(revisionString);
      OSSafeReleaseNULL(mediumTypeString);
      devDict->release();
      return;
    }

    result = devDict->setObject(kIOPropertyProductSerialNumberKey, serialNumberString)
      && devDict->setObject(kIOPropertyVendorNameKey, vendorString)
      && devDict->setObject(kIOPropertyProductNameKey, productString)
      && devDict->setObject(kIOPropertyProductRevisionLevelKey, revisionString)
      && devDict->setObject(kIOPropertyMediumTypeKey, mediumTypeString);
    serialNumberString->release();
    vendorString->release();
    productString->release();
    revisionString->release();
    mediumTypeString->release();
    if (!result) {
      devDict->release();
      return;
    }
  }

  setProperty(kIOPropertyDeviceCharacteristicsKey, devDict);
  devDict->release();
}
