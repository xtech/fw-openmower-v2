/*
 * Host-test stub for the firmware's GPS header.
 *
 * src/drivers/gps/gps_driver.h pulls ch.h/hal.h and the generated GpsServiceBase, which the
 * host cannot compile. The sound types only need the RTK enum, so this mirrors exactly the
 * firmware definition (GpsDriver::GpsState::RTKType, see gps_driver.h) and nothing else.
 */

#ifndef XBOT_DRIVER_GPS_GPS_DRIVER_H
#define XBOT_DRIVER_GPS_GPS_DRIVER_H

namespace xbot::driver::gps {

enum GpsRtkMode { RTK_NONE = 0, RTK_FLOAT = 1, RTK_FIX = 2 };

}  // namespace xbot::driver::gps

#endif  // XBOT_DRIVER_GPS_GPS_DRIVER_H
