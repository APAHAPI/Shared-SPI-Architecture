#ifndef BNO085_MULTI_H
#define BNO085_MULTI_H

// BNO085Multi — Phase 1 single-sensor baseline.
//
// Portable core: types, SHTP transport, SH-2 client, sensor state machine and
// the binary output encoder. None of it depends on Arduino, which is what makes
// the host tests possible.
#include "BNO085Config.h"
#include "BNO085Types.h"
#include "BNO085Manager.h"
#include "BNO085Node.h"
#include "BNO085Sensor.h"
#include "diag/Logger.h"
#include "output/IOutputSink.h"
#include "util/TimeDelta.h"

#if defined(ARDUINO)
#include "hal/Esp32SpiHal.h"
#include "hal/SpiBusManager.h"
#include "output/ArduinoSink.h"
#endif

// kLibraryVersion lives in BNO085Config.h so portable code can use it.

#endif // BNO085_MULTI_H
