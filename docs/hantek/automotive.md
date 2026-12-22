# Automotive test presets (Vehicle diagnosis)

Menu: MENU key, F1 (Vehicle diagnosis) -> group -> preset; ENTER/F4 applies and opens the scope screen with a one-line hint for 8 s.
Shell: `auto list`, `auto info <id>`, `auto apply <id>` (settings only; press SCOPE after).
Code: `code/app/src/auto_presets.c` (const table, flash), `screens/screen_auto.c` (menu), `screens/screen_auto_apply.c` (apply + shell).
Values are authored from typical automotive signal levels, not taken from stock firmware; the list of tests mirrors the stock feature list (awto-2000#280).

## Conventions

- V/div and trigger are as shown on screen; the input range is V/div / probe (10:1 -> 100 V/div = 10 V/div at the input, 800 V span).
- Trigger level in table is on CH1, as shown (probe applied). Applied through the calibrated level conversion of `:TRIGger:EDGe:LEVel` and the trigger source set to CH1; trigger position (hpos %, of the 12 divisions) and the auto sweep are applied for real.
- A preset whose level or position cannot be placed (level beyond the +-5 div ADC window, position at a roll timebase or in digital mode) applies the rest and reports it: `:AUTomotive:PRESet` queues -221, the screen hint says so. Roll timebases (100 ms/div and slower) have no trigger: those presets use hpos 50.
- Flags: `fall` falling edge, `ac1`/`ac2` AC coupling, `auto` slow signal that wants free-run (needs sweep setter).
- Input ranges are the 10 OEM steps 10 mV..10 V/div; slowest timebase today is 2 ms/div.

## Pending WS-S setters

| Need | Used by | Today |
|---|---|---|
| probe attenuation (scale labels/readouts) | all 10:1 presets | front end gets V/div / probe; screen shows the input-side V/div |
| horizontal position (trigger at hpos %) | all presets | done (awto-2000#386) |
| timebase above 2 ms/div (to 1 s/div) | slow sensors, cranking, charging | clamped to 2 ms/div, hint says so |
| auto / free-run trigger sweep | `auto` flag presets | done (awto-2000#386) |
| vertical offset | charging, cranking (12/24 V on 5/10 V/div) | none; levels sit +2..3 div |
| CH2 acquisition | combo and 2-channel presets | CH2 front end set, capture is CH1 only |

## Presets

### Ignition

| id | preset | CH1 /div | CH2 /div | time/div | trig | flags | why |
|---|---|---|---|---|---|---|---|
| 0 | Primary: coil negative | 100 V 10:1 | - | 5 ms | 60 V rise | - | Spark spike to ~400 V (100 V/div x 8 = 800 V span clears it); 5 ms/div shows firing + burn + dwell of one event at idle; trig on the spike edge |
| 1 | Primary: DIS wasted spark | 100 V 10:1 | - | 5 ms | 60 V rise | - | Two plugs per coil, same ~400 V scale; one event per crank half-turn, 5 ms/div |
| 2 | Primary: coil-on-plug driver | 100 V 10:1 | - | 2 ms | 100 V rise | - | Driver clamp ~350-400 V; dwell is ~2-4 ms so 2 ms/div; trig above 100 V ignores dwell-edge noise |
| 3 | Primary: dwell (coil neg 1:1) | 5 V 1:1 | - | 2 ms | 6 V fall | fall | 1:1 at 5 V/div resolves the 12 V dwell step the 100 V/div views hide; trig on dwell-start fall |
| 4 | Secondary: king lead | 2 V 1:1 | - | 2 ms | 1.5 V rise | ac1 | Pickup output is a few volts, polarity depends on clamp direction (TRIG flips edge); AC removes drift; 2 ms/div = full firing event |
| 5 | Secondary: plug lead | 1 V 1:1 | - | 2 ms | 1 V rise | ac1 | Per-cylinder lead gives smaller signal than king lead: 1 V/div |
| 6 | Secondary: burn time | 1 V 1:1 | - | 500 us | 1 V rise | ac1 | Burn is ~1-2 ms; 500 us/div gives 6 ms span with the firing line at the left |
| 7 | Secondary: COP boot | 500 mV 1:1 | - | 1 ms | 500 mV rise | ac1 | COP pickup is weaker than lead pickup: 500 mV/div |
| 8 | Combo: primary + secondary | 100 V 10:1 | 2 V 1:1 | 5 ms | 60 V rise | ac2 | Primary and secondary of one event on one time axis; trig on primary spike |
| 9 | Combo: primary + injector | 100 V 10:1 | 20 V 10:1 | 5 ms | 60 V rise | - | Spark timing vs injector pulse; injector flyback ~60 V so 20 V/div on CH2 |
| 10 | Combo: primary + crank | 100 V 10:1 | 5 V 1:1 | 10 ms | 60 V rise | - | Spark vs crank tooth pattern over ~1 rev at idle; 5 V/div covers VR amplitude |

### Sensors

| id | preset | CH1 /div | CH2 /div | time/div | trig | flags | why |
|---|---|---|---|---|---|---|---|
| 11 | Air flow: analog (hot film) | 1 V 1:1 | - | 500 ms | 2.5 V rise | auto | 0.5-4.5 V analog, response over seconds: 1 V/div, very slow timebase, auto trigger |
| 12 | Air flow: frequency output | 2 V 1:1 | - | 500 us | 2.5 V rise | - | 5 V square, ~0.5-3 kHz: 2 V/div, 500 us/div shows several cycles; trig mid-level |
| 13 | Camshaft: Hall | 2 V 1:1 | - | 20 ms | 2.5 V rise | - | 5/12 V square at half crank speed; 20 ms/div spans idle cam revolution |
| 14 | Camshaft: inductive | 2 V 1:1 | - | 20 ms | 1 V rise | - | AC from a VR sensor, ~1-5 V over the speed range: 2 V/div, zero-centred |
| 15 | Crankshaft: inductive | 2 V 1:1 | - | 10 ms | 1 V rise | - | AC few volts at engine speed; 10 ms/div spans ~1.5 rev at idle so the missing-tooth gap shows |
| 16 | Crankshaft: Hall / optical | 2 V 1:1 | - | 10 ms | 2.5 V rise | - | Square 5 V logic, same 10 ms/div as VR view |
| 17 | Crank + cam sync | 2 V 1:1 | 2 V 1:1 | 20 ms | 1 V rise | - | Phase of cam edge vs crank gap; both 2 V/div, trig on crank |
| 18 | Distributor: pickup coil | 2 V 1:1 | - | 10 ms | 1 V rise | - | VR pickup, few volts AC; one revolution of a 4-8 cyl distributor within 120 ms |
| 19 | Distributor: Hall / optical | 2 V 1:1 | - | 10 ms | 2.5 V rise | - | Square logic output, trig mid-level |
| 20 | Lambda: zirconia (narrow) | 200 mV 1:1 | - | 1 s | 450 mV rise | auto | 0.1-0.9 V, switching ~1 Hz when closed loop: 200 mV/div, 1 s/div, trig at 450 mV mid-point |
| 21 | Lambda: wideband analog | 1 V 1:1 | - | 1 s | 2.5 V rise | auto | Wideband controller outputs 0-5 V linear: 1 V/div, slow |
| 22 | Lambda: titania | 1 V 1:1 | - | 1 s | 2.5 V rise | auto | Titania sensor swings 0-5 V around ~2.5 V threshold; 1 V/div |
| 23 | Lambda: heater drive | 5 V 1:1 | - | 5 ms | 6 V fall | fall | 12 V PWM heater control; 5 V/div covers 14 V; 5 ms/div shows duty |
| 24 | Throttle position (pot) | 1 V 1:1 | - | 500 ms | 2.5 V rise | auto | 0.5-4.5 V potentiometer: 1 V/div, slow sweep |
| 25 | Accelerator pedal (dual track) | 1 V 1:1 | 1 V 1:1 | 500 ms | 2.5 V rise | auto | Two tracks (second often half-scale) compared on same 1 V/div |
| 26 | ABS: wheel speed inductive | 2 V 1:1 | - | 5 ms | 500 mV rise | - | AC rising with speed, few volts: 2 V/div, 5 ms/div for ~300 Hz teeth |
| 27 | ABS: wheel speed active | 2 V 1:1 | - | 2 ms | 2.5 V rise | - | Active sensor gives 0/5 V (or 0/12 V clipped) square; 2 ms/div |
| 28 | Coolant temperature (NTC) | 1 V 1:1 | - | 1 s | 2.5 V rise | auto | NTC divider 0.2-4.5 V, changes over minutes: 1 V/div, slowest range |
| 29 | Knock sensor (piezo) | 500 mV 1:1 | - | 5 ms | 200 mV rise | ac1 | Piezo output 10 mV to ~1 V; AC removes bias; 5 ms/div |
| 30 | MAP: analog | 1 V 1:1 | - | 500 ms | 2.5 V rise | auto | 0.5-4.5 V vs manifold pressure: 1 V/div, slow |
| 31 | MAP: frequency output | 2 V 1:1 | - | 2 ms | 2.5 V rise | - | Frequency type ~90-160 Hz square: 2 ms/div |
| 32 | Road speed: inductive | 2 V 1:1 | - | 5 ms | 1 V rise | - | VR output rises with speed; 2 V/div, 5 ms/div |
| 33 | Road speed: Hall / digital | 2 V 1:1 | - | 5 ms | 2.5 V rise | - | Square 5/12 V; 2 V/div, mid trigger |

### Bus

| id | preset | CH1 /div | CH2 /div | time/div | trig | flags | why |
|---|---|---|---|---|---|---|---|
| 34 | CAN high-speed: CAN-H | 1 V 1:1 | - | 10 us | 3 V rise | - | CAN-H recessive 2.5 V, dominant 3.5 V at 500 kbit/s (2 us bit): 1 V/div, 10 us/div = 60 bits; trig 3.0 V |
| 35 | CAN high-speed: CAN-L | 1 V 1:1 | - | 10 us | 2 V fall | fall | CAN-L recessive 2.5 V, dominant 1.5 V; trig falling through 2.0 V |
| 36 | CAN high-speed: H + L | 1 V 1:1 | 1 V 1:1 | 10 us | 3 V rise | - | Both lines mirrored about 2.5 V; compare symmetry and levels |
| 37 | CAN 250 kbit/s (truck) | 1 V 1:1 | - | 20 us | 3 V rise | - | Same levels at 4 us bit: 20 us/div = 60 bits |
| 38 | CAN 125 kbit/s (body) | 1 V 1:1 | - | 50 us | 3 V rise | - | 8 us bit: 50 us/div = 75 bits |
| 39 | CAN low-speed fault tolerant | 1 V 1:1 | - | 50 us | 2 V rise | - | Low-speed CAN-H swings 0 to ~3.6 V at 125 kbit/s; trig 2 V |
| 40 | LIN bus | 5 V 1:1 | - | 1 ms | 6 V fall | fall | 12 V battery-level, 19.2 kbit/s (52 us bit), frame ~10 ms: 5 V/div, 1 ms/div; trig on break fall |
| 41 | K-line (ISO 9141 / KWP) | 5 V 1:1 | - | 5 ms | 6 V fall | fall | 12 V level at 10.4 kbit/s (~96 us bit); 5 ms/div shows a message start |
| 42 | FlexRay BP | 1 V 1:1 | - | 500 ns | 2.8 V rise | - | 2.5 V common-mode, +/-0.6 V swing at 10 Mbit/s (100 ns bit): 1 V/div (the 2.8 V level is beyond the +-5.1 div window at 500 mV/div), 500 ns/div = 60 bits |
| 43 | FlexRay BP + BM | 1 V 1:1 | 1 V 1:1 | 500 ns | 2.8 V rise | - | Differential pair against each other; same scale |

### Engine

| id | preset | CH1 /div | CH2 /div | time/div | trig | flags | why |
|---|---|---|---|---|---|---|---|
| 44 | Injector: petrol | 20 V 10:1 | - | 2 ms | 8 V fall | fall | Low-side driven, flyback ~60 V: 10:1 at 20 V/div = +/-80 V; trig on turn-on fall; 2 ms/div for idle pulse |
| 45 | Injector: peak and hold | 20 V 10:1 | - | 1 ms | 8 V fall | fall | Peak-and-hold current shaping makes steps in the pulse; 1 ms/div |
| 46 | Injector: GDI high pressure | 20 V 10:1 | - | 500 us | 10 V fall | fall | Boost voltage ~60-90 V: 20 V/div at 10:1 holds it |
| 47 | Injector: diesel solenoid | 20 V 10:1 | - | 500 us | 10 V fall | fall | Common-rail solenoid boost ~50-80 V, pulses of 0.2-2 ms |
| 48 | Injector: diesel piezo | 50 V 10:1 | - | 200 us | 30 V rise | - | Piezo drive to ~200 V: 50 V/div at 10:1; 200 us/div |
| 49 | Glow plug: control PWM | 5 V 1:1 | - | 10 ms | 6 V fall | fall | 12 V switched, tens of Hz: 5 V/div, 10 ms/div |
| 50 | Glow plug: switch-on supply | 5 V 1:1 | - | 50 ms | 8 V fall | fall | Supply sag when relay closes; fall trigger; 50 ms/div |
| 51 | Fuel pump: control PWM | 5 V 1:1 | - | 2 ms | 6 V fall | fall | PWM-controlled pumps: 12 V level, 2 ms/div |
| 52 | Fuel pump: current ripple | 200 mV 1:1 | - | 5 ms | 100 mV rise | ac1 | Clamp output (e.g. 100 mV/A) AC coupled shows commutator ripple |
| 53 | EGR valve: solenoid PWM | 5 V 1:1 | - | 2 ms | 6 V fall | fall | 12 V PWM at 100-200 Hz: 5 V/div, 2 ms/div |
| 54 | EGR valve: position sensor | 1 V 1:1 | - | 500 ms | 2.5 V rise | auto | Pot feedback 0.5-4.5 V, slow |
| 55 | Idle valve: solenoid | 5 V 1:1 | - | 2 ms | 6 V fall | fall | Duty-controlled 2-wire valve, 12 V PWM |
| 56 | Idle valve: stepper | 5 V 1:1 | 5 V 1:1 | 10 ms | 6 V fall | fall | Stepper coil drive phases compared; 10 ms/div |
| 57 | Servo / throttle motor | 5 V 1:1 | - | 200 us | 6 V fall | fall | Fast PWM (kHz range): 200 us/div |
| 58 | Cooling fan: PWM | 5 V 1:1 | - | 2 ms | 6 V fall | fall | 12 V PWM at ~100 Hz: 2 ms/div |
| 59 | VVT solenoid | 5 V 1:1 | - | 2 ms | 6 V fall | fall | Oil control valve PWM, 100-300 Hz |
| 60 | Purge valve (EVAP) | 5 V 1:1 | - | 10 ms | 6 V fall | fall | Low-rate PWM (~10-30 Hz): 10 ms/div |
| 61 | Boost control solenoid | 5 V 1:1 | - | 5 ms | 6 V fall | fall | Turbo solenoid PWM, tens of Hz |
| 62 | Fuel rail pressure sensor | 1 V 1:1 | - | 500 ms | 2.5 V rise | auto | 0.5-4.5 V ratiometric, slow trace |

### Start & Charge

| id | preset | CH1 /div | CH2 /div | time/div | trig | flags | why |
|---|---|---|---|---|---|---|---|
| 63 | Charging: 12 V system | 5 V 1:1 | - | 200 ms | 0 mV rise | auto | 13.5-14.7 V regulated: 5 V/div keeps 14 V on screen (no offset control yet) |
| 64 | Charging: 24 V system | 10 V 1:1 | - | 200 ms | 0 mV rise | auto | 27-29 V regulated: 10 V/div |
| 65 | Alternator ripple: 12 V | 200 mV 1:1 | - | 1 ms | 100 mV rise | ac1 | Rectifier ripple at ~0.5-2 kHz; 200 mV/div AC; large p-p flags a bad diode |
| 66 | Alternator ripple: 24 V | 500 mV 1:1 | - | 1 ms | 200 mV rise | ac1 | Same on 24 V systems with 500 mV/div |
| 67 | Starting voltage: 12 V | 5 V 1:1 | - | 100 ms | 10 V fall | fall,auto | Cranking dip toward 9-10 V; fall through 10 V triggers; 100 ms/div |
| 68 | Starting voltage: 24 V | 10 V 1:1 | - | 100 ms | 20 V fall | fall,auto | Cranking dip toward 19-20 V |
| 69 | Starter: positive cable drop | 200 mV 1:1 | - | 100 ms | 200 mV rise | auto | Voltage drop over the feed cable at cranking; 200 mV/div |
| 70 | Starter: ground path drop | 200 mV 1:1 | - | 100 ms | 200 mV rise | auto | Same on ground side |
| 71 | Relative compression (clamp) | 200 mV 1:1 | - | 50 ms | 200 mV rise | ac1,auto | Cranking current ripples once per compression: AC, 50 ms/div for ~1 cycle at 200 rpm |
| 72 | Relative compression (volts) | 200 mV 1:1 | - | 50 ms | 100 mV rise | ac1,auto | Battery voltage ripple during cranking, same time scale |
| 73 | Alternator field PWM | 5 V 1:1 | - | 2 ms | 6 V fall | fall | Field drive PWM, 12 V level |
