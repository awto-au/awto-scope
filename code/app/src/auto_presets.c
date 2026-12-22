/* Vehicle-diagnosis scope presets; own values, rationale in docs/hantek/automotive.md.
 * Const: lives in flash (RAM is full). tb_ns/c*_mv are as shown on screen (probe applied). */
#include "auto_presets.h"

#define FALL AUTO_F_FALL
#define AC1  AUTO_F_AC1
#define AC2  AUTO_F_AC2
#define AUTO AUTO_F_AUTO

const struct auto_preset auto_presets[] = {
	/* Ignition */
	{ "Primary: coil negative", "10:1 probe on coil (-); gnd chassis", 5000000u, 100000, 0, 60000, 10, 1, 0, 20 },
	{ "Primary: DIS wasted spark", "10:1 probe on one coil-pack terminal", 5000000u, 100000, 0, 60000, 10, 1, 0, 20 },
	{ "Primary: coil-on-plug driver", "10:1 probe on COP driver pin (coil -)", 2000000u, 100000, 0, 100000, 10, 1, 0, 30 },
	{ "Primary: dwell (coil neg 1:1)", "1:1 probe on coil (-); spike clips", 2000000u, 5000, 0, 6000, 1, 1, FALL, 10 },
	{ "Secondary: king lead", "Capacitive pickup on coil-to-cap lead", 2000000u, 2000, 0, 1500, 1, 1, AC1, 20 },
	{ "Secondary: plug lead", "Capacitive pickup on one plug lead", 2000000u, 1000, 0, 1000, 1, 1, AC1, 20 },
	{ "Secondary: burn time", "Pickup on plug lead; read burn width", 500000u, 1000, 0, 1000, 1, 1, AC1, 10 },
	{ "Secondary: COP boot", "Pickup around COP boot or on coil body", 1000000u, 500, 0, 500, 1, 1, AC1, 20 },
	{ "Combo: primary + secondary", "CH1 10:1 coil (-), CH2 pickup on lead", 5000000u, 100000, 2000, 60000, 10, 1, AC2, 20 },
	{ "Combo: primary + injector", "CH1 10:1 coil (-), CH2 10:1 injector", 5000000u, 100000, 20000, 60000, 10, 10, 0, 20 },
	{ "Combo: primary + crank", "CH1 10:1 coil (-), CH2 crank sensor", 10000000u, 100000, 5000, 60000, 10, 1, 0, 20 },
	/* Sensors */
	{ "Air flow: analog (hot film)", "Signal pin to CH1; snap throttle", 500000000u, 1000, 0, 2500, 1, 1, AUTO, 50 },
	{ "Air flow: frequency output", "Signal pin to CH1", 500000u, 2000, 0, 2500, 1, 1, 0, 50 },
	{ "Camshaft: Hall", "Signal pin to CH1; crank engine", 20000000u, 2000, 0, 2500, 1, 1, 0, 30 },
	{ "Camshaft: inductive", "Both leads: sig to CH1, other to gnd", 20000000u, 2000, 0, 1000, 1, 1, 0, 30 },
	{ "Crankshaft: inductive", "VR sensor leads to CH1 and gnd", 10000000u, 2000, 0, 1000, 1, 1, 0, 30 },
	{ "Crankshaft: Hall / optical", "Signal pin to CH1", 10000000u, 2000, 0, 2500, 1, 1, 0, 30 },
	{ "Crank + cam sync", "CH1 crank, CH2 cam sensor", 20000000u, 2000, 2000, 1000, 1, 1, 0, 30 },
	{ "Distributor: pickup coil", "Pickup leads to CH1 and gnd", 10000000u, 2000, 0, 1000, 1, 1, 0, 30 },
	{ "Distributor: Hall / optical", "Signal pin to CH1", 10000000u, 2000, 0, 2500, 1, 1, 0, 30 },
	{ "Lambda: zirconia (narrow)", "Signal wire to CH1; warm engine", 1000000000u, 200, 0, 450, 1, 1, AUTO, 50 },
	{ "Lambda: wideband analog", "Controller analog out to CH1", 1000000000u, 1000, 0, 2500, 1, 1, AUTO, 50 },
	{ "Lambda: titania", "Signal wire to CH1", 1000000000u, 1000, 0, 2500, 1, 1, AUTO, 50 },
	{ "Lambda: heater drive", "Heater control pin, 1:1, gnd chassis", 5000000u, 5000, 0, 6000, 1, 1, FALL, 20 },
	{ "Throttle position (pot)", "Signal pin to CH1; sweep pedal", 500000000u, 1000, 0, 2500, 1, 1, AUTO, 50 },
	{ "Accelerator pedal (dual track)", "CH1 track 1, CH2 track 2", 500000000u, 1000, 1000, 2500, 1, 1, AUTO, 50 },
	{ "ABS: wheel speed inductive", "Sensor leads to CH1 and gnd; spin wheel", 5000000u, 2000, 0, 500, 1, 1, 0, 30 },
	{ "ABS: wheel speed active", "Signal pin to CH1; spin wheel", 2000000u, 2000, 0, 2500, 1, 1, 0, 30 },
	{ "Coolant temperature (NTC)", "Signal pin to CH1; warm engine", 1000000000u, 1000, 0, 2500, 1, 1, AUTO, 50 },
	{ "Knock sensor (piezo)", "Sensor lead to CH1; tap block", 5000000u, 500, 0, 200, 1, 1, AC1, 30 },
	{ "MAP: analog", "Signal pin to CH1; snap throttle", 500000000u, 1000, 0, 2500, 1, 1, AUTO, 50 },
	{ "MAP: frequency output", "Signal pin to CH1", 2000000u, 2000, 0, 2500, 1, 1, 0, 30 },
	{ "Road speed: inductive", "Sensor leads to CH1 and gnd", 5000000u, 2000, 0, 1000, 1, 1, 0, 30 },
	{ "Road speed: Hall / digital", "Signal pin to CH1", 5000000u, 2000, 0, 2500, 1, 1, 0, 30 },
	/* Bus */
	{ "CAN high-speed: CAN-H", "CAN-H to CH1, gnd to chassis", 10000u, 1000, 0, 3000, 1, 1, 0, 10 },
	{ "CAN high-speed: CAN-L", "CAN-L to CH1, gnd to chassis", 10000u, 1000, 0, 2000, 1, 1, FALL, 10 },
	{ "CAN high-speed: H + L", "CAN-H to CH1, CAN-L to CH2", 10000u, 1000, 1000, 3000, 1, 1, 0, 10 },
	{ "CAN 250 kbit/s (truck)", "CAN-H to CH1, gnd to chassis", 20000u, 1000, 0, 3000, 1, 1, 0, 10 },
	{ "CAN 125 kbit/s (body)", "CAN-H to CH1, gnd to chassis", 50000u, 1000, 0, 3000, 1, 1, 0, 10 },
	{ "CAN low-speed fault tolerant", "CAN-H to CH1, gnd to chassis", 50000u, 1000, 0, 2000, 1, 1, 0, 10 },
	{ "LIN bus", "LIN wire to CH1, gnd to chassis", 1000000u, 5000, 0, 6000, 1, 1, FALL, 10 },
	{ "K-line (ISO 9141 / KWP)", "Pin 7 to CH1, gnd to chassis", 5000000u, 5000, 0, 6000, 1, 1, FALL, 10 },
	{ "FlexRay BP", "BP wire to CH1, gnd to chassis", 500u, 1000, 0, 2800, 1, 1, 0, 10 },
	{ "FlexRay BP + BM", "BP to CH1, BM to CH2", 500u, 1000, 1000, 2800, 1, 1, 0, 10 },
	/* Engine */
	{ "Injector: petrol", "10:1 probe on injector control wire", 2000000u, 20000, 0, 8000, 10, 1, FALL, 10 },
	{ "Injector: peak and hold", "10:1 probe on injector control wire", 1000000u, 20000, 0, 8000, 10, 1, FALL, 10 },
	{ "Injector: GDI high pressure", "10:1 probe on injector wire", 500000u, 20000, 0, 10000, 10, 1, FALL, 10 },
	{ "Injector: diesel solenoid", "10:1 probe on injector wire", 500000u, 20000, 0, 10000, 10, 1, FALL, 10 },
	{ "Injector: diesel piezo", "10:1 probe on injector wire", 200000u, 50000, 0, 30000, 10, 1, 0, 10 },
	{ "Glow plug: control PWM", "Control pin to CH1, gnd chassis", 10000000u, 5000, 0, 6000, 1, 1, FALL, 20 },
	{ "Glow plug: switch-on supply", "Plug supply to CH1; key on", 50000000u, 5000, 0, 8000, 1, 1, FALL, 10 },
	{ "Fuel pump: control PWM", "Pump control wire to CH1", 2000000u, 5000, 0, 6000, 1, 1, FALL, 20 },
	{ "Fuel pump: current ripple", "Current clamp on pump feed; AC", 5000000u, 200, 0, 100, 1, 1, AC1, 30 },
	{ "EGR valve: solenoid PWM", "Control wire to CH1", 2000000u, 5000, 0, 6000, 1, 1, FALL, 20 },
	{ "EGR valve: position sensor", "Feedback pin to CH1", 500000000u, 1000, 0, 2500, 1, 1, AUTO, 50 },
	{ "Idle valve: solenoid", "Control wire to CH1", 2000000u, 5000, 0, 6000, 1, 1, FALL, 20 },
	{ "Idle valve: stepper", "CH1 coil A, CH2 coil B", 10000000u, 5000, 5000, 6000, 1, 1, FALL, 20 },
	{ "Servo / throttle motor", "H-bridge output to CH1", 200000u, 5000, 0, 6000, 1, 1, FALL, 20 },
	{ "Cooling fan: PWM", "Fan control wire to CH1", 2000000u, 5000, 0, 6000, 1, 1, FALL, 20 },
	{ "VVT solenoid", "Control wire to CH1", 2000000u, 5000, 0, 6000, 1, 1, FALL, 20 },
	{ "Purge valve (EVAP)", "Control wire to CH1", 10000000u, 5000, 0, 6000, 1, 1, FALL, 20 },
	{ "Boost control solenoid", "Control wire to CH1", 5000000u, 5000, 0, 6000, 1, 1, FALL, 20 },
	{ "Fuel rail pressure sensor", "Signal pin to CH1", 500000000u, 1000, 0, 2500, 1, 1, AUTO, 50 },
	/* Start & Charge */
	{ "Charging: 12 V system", "Probe battery posts, gnd to -", 200000000u, 5000, 0, 0, 1, 1, AUTO, 50 },
	{ "Charging: 24 V system", "Probe battery posts, gnd to -", 200000000u, 10000, 0, 0, 1, 1, AUTO, 50 },
	{ "Alternator ripple: 12 V", "AC coupled on battery posts; lights on", 1000000u, 200, 0, 100, 1, 1, AC1, 30 },
	{ "Alternator ripple: 24 V", "AC coupled on battery posts; lights on", 1000000u, 500, 0, 200, 1, 1, AC1, 30 },
	{ "Starting voltage: 12 V", "Battery posts, gnd to -; crank engine", 100000000u, 5000, 0, 10000, 1, 1, FALL|AUTO, 50 },
	{ "Starting voltage: 24 V", "Battery posts, gnd to -; crank engine", 100000000u, 10000, 0, 20000, 1, 1, FALL|AUTO, 50 },
	{ "Starter: positive cable drop", "CH1 across + cable; crank engine", 100000000u, 200, 0, 200, 1, 1, AUTO, 50 },
	{ "Starter: ground path drop", "CH1 across - cable/body; crank engine", 100000000u, 200, 0, 200, 1, 1, AUTO, 50 },
	{ "Relative compression (clamp)", "Current clamp on battery cable; AC", 50000000u, 200, 0, 200, 1, 1, AC1|AUTO, 10 },
	{ "Relative compression (volts)", "Battery posts; AC; crank engine", 50000000u, 200, 0, 100, 1, 1, AC1|AUTO, 10 },
	{ "Alternator field PWM", "Regulator field wire to CH1", 2000000u, 5000, 0, 6000, 1, 1, FALL, 20 },
};
const uint16_t auto_preset_count = 74;

const struct auto_group auto_groups[] = {
	{ "Ignition", 0, 11 },
	{ "Sensors", 11, 23 },
	{ "Bus", 34, 10 },
	{ "Engine", 44, 19 },
	{ "Start & Charge", 63, 11 },
};
const uint8_t auto_group_count = 5;
