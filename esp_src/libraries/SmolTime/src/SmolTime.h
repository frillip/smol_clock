/*
 * SmolTime: NTP for the ESP32, the one header a sketch needs. The client is a
 * struct the sketch declares: smol_time_client.h has the calls and an example,
 * smol_time_config.h what it is told, smol_time_status.h what it says.
 */
#ifndef SMOL_TIME_H
#define SMOL_TIME_H

#define SMOL_TIME_VERSION "0.1.0" // as in library.properties

#include "smol_time_client.h"
#include "smol_time_client_state.h"
#include "smol_time_compensation.h"
#include "smol_time_config.h"
#include "smol_time_network.h"
#include "smol_time_status.h"

#endif // SMOL_TIME_H
