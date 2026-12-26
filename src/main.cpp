// framework
#include <Arduino.h>

// needed for set_sys_clock_khz
#include "pico/stdlib.h"
// needed for irq_set_priority(), TIMER_IRQ_0..3, USBCTRL_IRQ
#include "hardware/irq.h"
//#include <intctl.h>
#include "hardware/timer.h"

// our app config
#include "Config.h"
#include "BootConfig.h"

#include "debug.h"

// midihelpers library clock handling
#include <clock.h>
#include <bpm.h>
#include <profiling.h>
#ifdef ENABLE_ARRANGER
    #include <arranger.h>
#endif
//#include "midi_usb/midi_usb_rp2040.h"

#include "sequencer/sequencing.h"
#include "sequencer/Multi/MultiSequencer.h"
#include "sequencer/Euclidian/Sequencer.h"
#include "sequencer/Insects/AntTrailPattern.h"
#include "sequencer/TuringMachine/TuringMachinePattern.h"

#ifdef ENABLE_PROFILING
    static void setup_profiling();
#endif

#ifdef ENABLE_STORAGE
    #include "storage/storage.h"
    #include "saveload_test.h"
#endif

#ifdef ENABLE_SCREEN
    #include "mymenu/screen.h"
    #ifdef ENABLE_ACCENTS
        #include "mymenu/menuitems_accent.h"
    #endif
    #ifndef SEQUENCER_PAGES_COMBINE
        #define SEQUENCER_PAGES_COMBINE 0
    #endif
    #ifndef OUTPUT_PROCESSOR_PAGES_COMBINE
        #define OUTPUT_PROCESSOR_PAGES_COMBINE false
    #endif
#endif
#ifdef ENABLE_REMOTE_VIEWER
    #include "remote_viewer_serial.h"
#endif

#ifdef ENABLE_CV_INPUT
    #include "cv_input.h"
    #ifdef ENABLE_CLOCK_INPUT_CV
        #include "cv_input_clock.h"
    #endif

    #include "inputs/cv_pitch_input.h"
#endif

#ifdef ENABLE_CV_OUTPUT
    #include "cv_output.h"
#endif

#include "outputs/output_processor.h"
#include "outputs/output_flexiarp.h"


#include "core_safe.h"

#include <atomic>
#include <SimplyAtomic.h>
#include "midi_usb/usb_midi_tx.h"


#ifdef USE_UCLOCK_GENERIC
    void uClockCheckTime(uint32_t micros_time) {
        static uint32_t last_micros = 0;
        uint32_t diff = micros_time - last_micros;
        if (diff > micros_per_tick) {
            last_micros = micros_time;
            uClock.handleInternalClock();
        }
    }
#endif

FLASHMEM void setup_parameter_outputs(IMIDICCTarget *);
FLASHMEM void create_midi_parameter_output_menu_items();

// todo: move this elsewhere?
RP2040DualMIDIOutputWrapper *output_wrapper;

#ifdef USE_TINYUSB
    // USBMIDITxQueue usb_midi_tx_queue;
    std::atomic<bool> g_usbmidi_tx_busy{false};
#endif

std::atomic<bool> started = false;
std::atomic<bool> ticked = false;
std::atomic<bool> settings_loaded = false;

void do_tick(uint32_t ticks);

// serial console to host, for debug etc
void setup_serial() {
    #ifdef WAIT_FOR_SERIAL
        Serial.begin(115200);
        Serial.setTimeout(0);

        while(!Serial) {};
    #endif
    #ifdef ENABLE_SERIAL_OUTPUT_QUEUE
        foundling::serial_output().begin();
    #endif
}

// call this when global clock should be reset
void global_on_restart() {
  set_restart_on_next_bar(false);

  //Serial.println(F("on_restart()==>"));
  clock_reset();
  last_processed_tick = -1;

    #ifdef ENABLE_ARRANGER
        if (arranger != nullptr) {
            arranger->on_restart();
        }
    #endif

    output_processor->on_restart();
  
  //send_midi_serial_stop_start();
  //behaviour_manager->on_restart();
  //Serial.println(F("<==on_restart()"));
}
void global_on_stop() {
  //Serial.println(F("on_stop()==>"));
  //clock_stop();
  //Serial.println(F("<==on_stop()"));
  menu->update_ticks(ticks);
}

void auto_handle_start();

void auto_handle_start_wrapper() {
    messages_log_add("auto_handle_start_wrapper()!");
    auto_handle_start();
}

#ifdef WAIT_FOR_SERIAL
    #define F(X) X
#endif

#if defined(PROCESS_PARAMETERS_ON_CORE_0) && defined(ENABLE_PARAMETERS)
    repeating_timer_t parameter_timer;
    bool parameter_repeating_callback(repeating_timer_t *rt) {
        if (started) {
            parameter_manager->throttled_update_cv_input__all(PARAMETERS_MS_BETWEEN_UPDATES, false, false);
        }
        return true;
    }
#endif

// #ifdef USE_TINYUSB
//     extern mutex_t __usb_mutex;
//     repeating_timer_t usb_timer;
//     bool usb_repeating_callback(repeating_timer_t *rt) {
//         // if (mutex_try_enter(&__usb_mutex, NULL)) {
//             while(USBMIDI.read()) {}
//             // mutex_exit(&__usb_mutex);
//         // }    
//         return true;
//     }
// #endif

void setup() {
    Debug_println("setup() starting");
    Debug_printf("at start of setup(), free RAM is %u\n", freeRam());
    #ifdef ENABLE_PROFILING
        setup_profiling();
    #endif

    // overclock the CPU so that we can afford all those CPU cycles drawing the UI!
    // 240mhz because, if we are to think about using the USB-Host-on-PIO thing, the system clock needs to be a multiple of 120mhz
    // set_sys_clock_khz(240000, true);
    // set_sys_clock_khz(300000, true);  // actually seems stable
    set_sys_clock_khz(240000, false);

    #ifdef USE_TINYUSB
        // usb_midi_tx_queue.begin();
        setup_serial();
        setup_usb();
        setup_midi();
    #endif

    ticked = false;
    started = false;

    setup_serial();
    Debug_printf("after setup_serial(), free RAM is %u\n", freeRam());

    conductor = new Conductor();

    #ifdef ENABLE_ARRANGER
        arranger = new Arranger();
        arranger->set_chord_sink(
            [=](const chord_identity_t &chord, bool requantise) {
                conductor->set_chord_identity(chord, requantise);
            }
        );
        // Default to progression-loop mode first; playlist mode can be enabled in settings.
        arranger->set_playback_mode(Arranger::LOOP_SECTION);
        arranger->set_progression_cadence(Arranger::PROGRESSION_PER_BAR);
        arranger->on_restart();
    #endif

    #ifdef USE_UCLOCK
        setup_uclock(do_tick, uClock.PPQN_24);
        set_bpm(120.0); //2001f);  // just for testing to make it a little bit easier to see if clock is slipping

        // Priority layout on Cortex-M0+ (RP2040/RP2350): only top 2 bits count,
        // so valid levels are 0x00 (highest) > 0x40 > 0x80 > 0xC0 (lowest).
        //
        // do_tick() previously blocked on the USB TX FIFO, so the timer alarm was
        // intentionally set LOW (0xC0) to let the USB drain ISR (0x80) preempt it.
        // Now that do_tick() writes only to a non-blocking ring buffer, that concern
        // is gone.  Give the clock alarms the HIGHEST priority so the tick fires as
        // precisely as possible regardless of concurrent USB, screen, or button work.
        //
        //   0x00  Timer alarms (uClock + usb_timer) -- fires immediately, low jitter
        //   0x40  IO_IRQ_BANK0  (buttons + encoder)
        //   0x80  USBCTRL_IRQ               (default)
        //   0xC0  (nothing assigned here now)
        irq_set_priority(TIMER0_IRQ_0, 0x00);
        irq_set_priority(TIMER0_IRQ_1, 0x00);
        irq_set_priority(TIMER0_IRQ_2, 0x00);
        irq_set_priority(TIMER0_IRQ_3, 0x00);
    #else
        setup_cheapclock();
    #endif
    set_global_restart_callback(global_on_restart);
    set_global_stop_callback(global_on_stop); 

    #if defined(ENABLE_CV_INPUT) && defined(ENABLE_CLOCK_INPUT_CV)
        set_clock_mode_changed_callback(clock_mode_changed);
    #endif

    setup_midi();
    Debug_printf("after setup_midi(), free RAM is %u\n", freeRam());
    #ifdef USE_TINYUSB
        setup_usb();
        Debug_printf("after setup_usb(), free RAM is %u\n", freeRam());
    #endif

    output_wrapper = new RP2040DualMIDIOutputWrapper();
    setup_output(output_wrapper, new ChosenDrumKitMIDIOutputProcessor(output_wrapper));
    setup_flexiarp_outputs(output_processor, output_wrapper, 4, 5);
    Debug_printf("after setup_output(), free RAM is %u\n", freeRam());

    #ifdef ENABLE_PARAMETERS
        #ifdef ENABLE_CV_INPUT
            setup_cv_input();
            Debug_printf("after setup_cv_input(), free RAM is\t%u\n", freeRam());

            setup_parameter_inputs();
            Debug_printf("after setup_parameter_inputs(), free RAM is\t%u\n", freeRam());
        #endif
        #ifdef ENABLE_CV_INPUT  // these are midi outputs!
            setup_parameter_outputs(output_wrapper);
            Debug_printf("after setup_parameter_outputs(), free RAM is\t%u\n", freeRam());
        #endif
    #endif

    #ifdef ENABLE_SCREEN
        //delay(1000);    // see if giving 1 second to calm down will help reliability of screen initialisation... it does not. :(
        Debug_printf("before setup_screen(), free RAM is %u\n", freeRam());
        setup_screen(BUTTON_ACTIVE_ON_STATE);
        Debug_printf("after setup_screen(), free RAM is %u\n", freeRam());
    #endif

    // check if the two buttons are held down, if so, enter firmware reset mode as quickly as possible!
    #ifdef ENABLE_SCREEN
        pushButtonA.update(); 
        pushButtonB.update();
        if (pushButtonA.read() && pushButtonB.read()) {
            reset_upload_firmware();
        }
        #ifdef PIN_BUTTON_C
            pushButtonC.update();
        #endif

        pushButtonA.resetStateChange();
        pushButtonB.resetStateChange();
        #ifdef PIN_BUTTON_C
            pushButtonC.resetStateChange();
        #endif
    #endif

    #ifdef ENABLE_EUCLIDIAN

        #ifdef ENABLE_ACCENTS
            //global_accent_source = new StepAccentSource(TIME_SIG_MAX_STEPS_PER_BAR);
            global_accent_source = new SimpleAccentSource();
        #endif
        
        //Serial.println("setting up sequencer..");
        sequencer = new MultiSequencer();

        // set up Euclidian Sequencer and patterns, and add to MultiSequencer
        EuclidianSequencer *euclidian_sequencer = new EuclidianSequencer(
            output_processor->nodes,
            // "Pattern ",
            25, 
            NUM_GLOBAL_DENSITY_GROUPS
        );
        output_processor->configure_sequencer(euclidian_sequencer);
        euclidian_sequencer->initialise_patterns();
        euclidian_sequencer->reset_patterns();
        output_processor->setup_parameters();
        setup_output_processor_parameters();
        ((MultiSequencer*)sequencer)->addSequencer(euclidian_sequencer);

        // set up Insect Sequencer and patterns, and add to MultiSequencer
        SimpleSequencer *insect_sequencer = new SimpleSequencer(output_processor->nodes);
        // insect_sequencer->add_pattern(new AntTrailPattern(output_processor->nodes));
        // set up Turing Machine pattern
        // TODO: rename this, move it somewhere else, it's not really an "insect" pattern
        TuringMachinePattern *tm_pattern = new TuringMachinePattern(output_processor->nodes);
        // #ifdef ENABLE_STORAGE
        //     tm_pattern->set_path_segment("pattern_0");
        // #endif
        tm_pattern->set_steps(16);
        tm_pattern->set_output(output_processor->get_output_for_label("Melody"));
        insect_sequencer->add_pattern(tm_pattern);
        ((MultiSequencer*)sequencer)->addSequencer(insect_sequencer);
        
        #ifdef ENABLE_BUTTON_MATRIX
            Debug_printf("before setup_button_matrix(), free RAM is %u\n", freeRam());
            //setup_button_matrix();
            menu->register_button_matrix_event_callback(0, 3, [=](int x, int y, bool pressed) {
                // toggle locking of Euclidian patterns
                if (!pressed) 
                    return;
                euclidian_sequencer->toggle_mutate_enabled();
                if(euclidian_sequencer->is_mutate_enabled()) {
                    menu->set_last_message("Euclidian mutation enabled", GREEN);
                } else {
                    menu->set_last_message("Euclidian mutation disabled", RED);
                }
            });
            menu->register_button_matrix_event_callback(1, 3, [=](int x, int y, bool pressed) {
                // toggle turing machine lock on/off
                if (pressed) {
                    if (tm_pattern->toggle_locked()) {
                        menu->set_last_message("Turing Machine pattern locked", RED);
                    } else {
                        menu->set_last_message("Turing Machine pattern unlocked", GREEN);
                    }
                }
            });
            Debug_printf("after setup_button_matrix(), free RAM is %u\n", freeRam());
        #endif

        #if defined(ENABLE_PARAMETERS)
            parameter_manager->addInput(tm_pattern);

            #ifdef ENABLE_SHUFFLE
                parameter_manager->addParameters(shuffle_pattern_wrapper.getParameters());
            #endif

            #ifdef ENABLE_SCALES
                // the Harmony page's parameters (walk, root, mode, chord): without this their
                // modulation slots show in the menu but are never applied
                parameter_manager->addParameters(conductor->get_parameters());
            #endif

            //Serial.println("..calling sequencer.getParameters()..");
            ParameterList *params = sequencer->getParameters();
            Debug_printf("after setting up sequencer parameters, free RAM is %u\n", freeRam());
        #endif
        
        Debug_printf("after setup_output_processor_parameters(), free RAM is\t%u\n", freeRam());
        #ifdef ENABLE_SCREEN
            #ifdef ENABLE_ACCENTS
                global_accent_source->make_menu_items();
            #endif

            // need to make sure all the outputs etc are added to the output_processorbefore we call this
            sequencer->make_menu_items(menu, SEQUENCER_PAGES_COMBINE);    // 0 = COMBINE_NONE, which TODO: we should make into a global or something to be shared amongst different menu-capable things
            menu->select_page(0);   // todo: why do we do this?
            Debug_printf("after setting up sequencer and menus, free RAM is %u\n", freeRam());
        #endif

    #endif


    #if defined(ENABLE_SCREEN) && defined(ENABLE_PARAMETERS)
        //menu->add_page("Parameter Inputs");
        Debug_printf("before setup_parameter_menu(), free RAM is %u\n", freeRam());
        setup_parameter_menu();
        Debug_printf("after setup_parameter_menu(), free RAM is %u\n", freeRam());
    #endif

    #if defined(ENABLE_PARAMETERS) && defined(ENABLE_CV_INPUT)
        setup_cv_pitch_inputs(output_processor);
        Debug_printf("after setup_cv_pitch_inputs(), free RAM is %u\n", freeRam());
    #endif

    #ifdef ENABLE_PARAMETERS
        // Canonical one-time defaults init after all inputs/outputs are registered.
        parameter_manager->setDefaultParameterConnections();
    #endif

    #ifdef ENABLE_SCREEN
        #ifdef ENABLE_CV_INPUT
            Debug_printf("before setup_cv_pitch_inputs_menu(), free RAM is %u\n", freeRam());
            setup_cv_pitch_inputs_menu();
            Debug_printf("after setup_cv_pitch_inputs_menu(), free RAM is %u\n", freeRam()); Serial_flush();
        #endif
        #ifdef ENABLE_PARAMETERS
            Debug_printf("before create_midi_parameter_output_menu_items(), free RAM is %u\n", freeRam()); Serial_flush();
            //Serial.println("bouta create_midi_parameter_output_menu_items?"); Serial.flush();
            create_midi_parameter_output_menu_items();
            Debug_printf("after create_midi_parameter_output_menu_items(), free RAM is %u\n", freeRam()); Serial_flush();
        #endif
        //Serial.println("getting this far 2?"); Serial.flush();
        Debug_printf("before output_processor->create_menu_items(), free RAM is %u\n", freeRam()); Serial_flush();
        output_processor->create_menu_items(OUTPUT_PROCESSOR_PAGES_COMBINE);
        Debug_printf("after creating output wrapper and processor menuitems, free RAM is %u\n", freeRam()); Serial_flush();
        setup_debug_menu();
        Debug_printf("after setup_debug_menu(), free RAM is %u\n", freeRam());
        Debug_printf("before output_wrapper->create_menu_items(), free RAM is %u\n", freeRam()); Serial_flush();
        output_wrapper->create_menu_items();
        menu->setup_quickjump();

        menu->select_page(0);
    #endif

    #ifdef ENABLE_CV_OUTPUT
        setup_cv_output();
    #endif

    #ifdef LOAD_CALIBRATION_ON_BOOT
        parameter_manager->load_all_calibrations();
    #endif

    // setup the saveloadlib tree
    #ifdef ENABLE_STORAGE
        Serial_println("Setting up saveloadlib..."); Serial_flush();
        setup_saveloadlib();
        Serial_println("Finished setting up saveloadlib!"); Serial_flush();

        parameter_manager->save_system_settings_callback = []() -> bool {
            return save_system_settings();
        };
        parameter_manager->load_system_settings_callback = []() -> bool {
            return load_system_settings();
        };

        // load system settings from flash, if they exist
        Serial_println("Loading system settings..."); Serial_flush();
        load_system_settings();
        settings_loaded = true;
        Serial_println("Finished loading system settings!"); Serial_flush();
        
        #ifdef ENABLE_TESTSAVELOAD
            test_object->create_menu_items();
        #endif
    #else
        settings_loaded = true;
    #endif

    //started = true;

    #ifdef DEBUG_ENVELOPES
        set_bpm(10);
    #endif

    #ifdef ENABLE_SCREEN
        #ifdef ENABLE_PROFILE_ON_STARTUP
            menu->setProfileEnable(true);    // enable the FPS + RAM display on startup
        #endif
        char startup_msg[64];
        #ifdef ENABLE_PSRAM
            snprintf(startup_msg, sizeof(startup_msg), "Started up, free RAM=%uK, free extRAM=%uMB", (unsigned)freeRam()/1024, (unsigned)rp2040.getFreePSRAMHeap() / 1024 / 1024);
        #else
            snprintf(startup_msg, sizeof(startup_msg), "Started up, free RAM=%uK", (unsigned)freeRam()/1024);
        #endif
        menu->set_last_message(startup_msg);
    #endif

    Debug_printf("at end of setup(), free RAM is %u\n", freeRam());

    Debug_println("setup() finished!");

    #ifdef USE_UCLOCK
        //if (Serial) Serial.println("Starting uClock...");
        //Serial_flush();
        clock_reset();
        clock_start();
        //if (Serial) Serial.println("Started uClock!");
        //Serial_flush();
    #endif
    started = true;

    // set up repeating timers to process tasks
    #if defined(PROCESS_PARAMETERS_ON_CORE_0) && defined(ENABLE_PARAMETERS)
        add_repeating_timer_ms(5, parameter_repeating_callback, nullptr, &parameter_timer);
    #endif
    // #ifdef USE_TINYUSB
    //      this causes problems when we try and send+receive USB MIDI data and USB serial data simultaneously -- have to do it in loop() outside of interrupt instead!
    //     add_repeating_timer_us(100, usb_repeating_callback, nullptr, &usb_timer);
    // #endif

}

//volatile bool ticked = false;

#define LOOP_AVG_COUNT 50
uint_fast32_t loop_averages[LOOP_AVG_COUNT];
uint_fast32_t loop_average = 0;
uint_fast8_t pos = 0;
void add_loop_length(int length) {
    loop_averages[pos] = length;
    pos++;
    if (pos>=LOOP_AVG_COUNT) {
        uint_fast32_t c = 0;
        for (uint_fast32_t i = 0 ; i < LOOP_AVG_COUNT ; i++) {
            c += loop_averages[i];
        }
        loop_average = c / LOOP_AVG_COUNT;
        pos = 0;
    }
}

void dispatch_serial_commands() {
    #ifdef ENABLE_REMOTE_VIEWER
    dispatch_viewer_commands();
    #endif
}

void read_serial_buffer() {
    #ifdef ENABLE_REMOTE_VIEWER
    read_viewer_serial();
    #endif
}

bool menu_tick_pending = false;
//uint32_t menu_tick_pending_tick = -1;

// ── Profiling slots (declared at file scope so they are safe to use from the
//    uClock ISR, which calls do_tick — function-local statics have a guard
//    variable whose initialisation can race with the first ISR call.) ────────
PROFILE_SLOT_DECL(p_dotick,            "do_tick [total]");
PROFILE_SLOT_DECL(p_sequencer_ontick,  "do_tick seq::on_tick");
PROFILE_SLOT_DECL(p_outproc_process,   "do_tick outproc::process");
PROFILE_SLOT_DECL(p_cv_chord_process,  "do_tick cv_chord::process");
PROFILE_SLOT_DECL(p_menu_update_ticks, "loop menu::update_ticks");
PROFILE_SLOT_DECL(p_output_proc_loop,  "loop output_proc::loop");
PROFILE_SLOT_DECL(p_deferred_recomputes, "loop seq::deferred_recomputes");
PROFILE_SLOT_DECL(p_midi_drain,        "loop midi drain()");
PROFILE_SLOT_DECL(p_menu_update_inputs,"loop menu::update_inputs");

// Spike thresholds — set to ~2–3× observed average so only genuine outliers are
// captured.  Tune after a fresh profile_reset_all() + profile_print_all() run.
// Values are in microseconds.  Called from setup() so they're set before any tick fires.
FLASHMEM static void setup_profiling() {
    PROFILE_SET_SPIKE_THRESHOLD(p_dotick,             2000);  // avg ~670µs post-ring-buffer
    PROFILE_SET_SPIKE_THRESHOLD(p_sequencer_ontick,   1500);  // avg ~450µs post-ring-buffer
    PROFILE_SET_SPIKE_THRESHOLD(p_outproc_process,     300);  // avg ~110µs (fires every 16th)
    PROFILE_SET_SPIKE_THRESHOLD(p_cv_chord_process,    300);  // avg ~140µs
    PROFILE_SET_SPIKE_THRESHOLD(p_menu_update_ticks,  3000);  // avg ~1.9ms
    PROFILE_SET_SPIKE_THRESHOLD(p_output_proc_loop,    200);  // avg ~36µs post-ring-buffer
    PROFILE_SET_SPIKE_THRESHOLD(p_deferred_recomputes, 2000); // deferred make_euclid() for all 20 patterns; expect ~1ms per step
    PROFILE_SET_SPIKE_THRESHOLD(p_midi_drain,          200);  // should now be near-zero: peek+FIFO check before each send
    PROFILE_SET_SPIKE_THRESHOLD(p_menu_update_inputs,  200);  // avg ~15µs
    // Note: thresholds for the Core 1 rendering slots (draw_screen, cv_input_update)
    //       are set in screen.cpp since those slots are static to that translation unit.

    // Spike modulo — show tick%N alongside each spike so you can see which
    // phase of the clock cycle the outlier occurred on.  At PPQN=24:
    //   % 6  = position within a 16th note (0..5)
    //   % 24 = position within a beat      (0..23)
    //   % 96 = position within a bar       (0..95)
    PROFILE_SET_SPIKE_MODULO(p_dotick,             96);  // bar phase
    PROFILE_SET_SPIKE_MODULO(p_sequencer_ontick,   96);  // bar phase — key for finding pattern-rotation spikes
    PROFILE_SET_SPIKE_MODULO(p_outproc_process,     6);  // 16th phase — should always be 0
    PROFILE_SET_SPIKE_MODULO(p_cv_chord_process,    6);  // 16th phase
    PROFILE_SET_SPIKE_MODULO(p_menu_update_ticks,  96);  // bar phase
    PROFILE_SET_SPIKE_MODULO(p_output_proc_loop,   96);  // bar phase at time of spike
    PROFILE_SET_SPIKE_MODULO(p_deferred_recomputes, 6);  // 16th phase — should align with step boundaries
    PROFILE_SET_SPIKE_MODULO(p_midi_drain,         96);  // bar phase — correlate with burst sends on bar boundaries
}

void do_tick(uint32_t in_ticks) {
    static uint32_t last_tick = -1;

    if (in_ticks == last_tick) {
        //Serial.printf("Got duplicate tick %u, ignoring\n", in_ticks);
        return;
    }
    last_tick = in_ticks;

    // if (is_bpm_on_beat(in_ticks)) {
    //     Serial.printf("DOOF!\n");
    // }
    //return; // with this early return, and with core1 set to do nothing, clock loses about 5ms every seconds.
    // with early return, and without locking in draw_screen, clock loses about 2-4ms every second.
    // without early return, and without locking in draw_screen, clock loses about 19ms every second.
    // removing the ATOMIC()s in this function makes no apparent difference to clock drift.

    PROFILE_SCOPE(p_dotick);
    PROFILE_SET_TICK(in_ticks);  // capture tick number for spike correlation
    #ifdef USE_UCLOCK
        ::ticks = in_ticks;
        // todo: hmm non-USE_UCLOCK mode doesn't actually use the in_ticks passed in here..?
    #endif
    //if (Serial) Serial.printf("ticked %u\n", ticks);
    if (is_restart_on_next_bar() && is_bpm_on_bar(ticks)) {
        //if (debug) Serial.println(F("do_tick(): about to global_on_restart"));
        global_on_restart();
        // After clock_reset() ticks=0. Without this, uClock's next callback fires do_tick(0)
        // which is not caught by the duplicate guard (last_tick==N) and on_bar(0) fires twice.
        last_tick = 0;
        set_restart_on_next_bar(false);
    }

    #ifdef ENABLE_ARRANGER
        if (arranger != nullptr) {
            if (is_bpm_on_bar(ticks)) {
                arranger->on_bar(BPM_CURRENT_BAR_OF_PHRASE);
            }
            if (is_bpm_on_phrase(ticks)) {
                arranger->on_end_phrase(BPM_CURRENT_PHRASE);
            }
        }
    #endif

    output_wrapper->sendClock();

    //return; // with early return here, clock drift drops to 3-6ms every second

    parameter_manager->tick_sh();

    #ifdef ENABLE_EUCLIDIAN
        // removing this is_running() block gives us 4-7ms clock drift every second
        // so, this seems like a candidate for optimisation if we want to reduce clock drift.
        if (sequencer->is_running()) {
            PROFILE_START(p_sequencer_ontick);
            sequencer->on_tick(ticks);
            PROFILE_STOP(p_sequencer_ontick);
        }
        // Tradeoff note:
        // We intentionally process outputs on EVERY tick (not just 16th boundaries)
        // to avoid quantized trigger latency on chord/note events.
        // This costs more CPU, but timing feels noticeably tighter.
        // Previous behaviour:
        // if (is_bpm_on_sixteenth(ticks) && output_processor->is_enabled()) {
        if (output_processor->is_enabled()) {
            if (is_bpm_on_phrase(ticks)) {
                output_processor->on_phrase(BPM_CURRENT_PHRASE);
            }
            if (is_bpm_on_bar(ticks)) {
                output_processor->on_bar(BPM_CURRENT_BAR);
            }
            PROFILE_START(p_outproc_process);
            output_processor->process();
            PROFILE_STOP(p_outproc_process);
        }
    #endif

    //return;   // early return here makes little difference to clock drift

    PROFILE_START(p_cv_chord_process);
    cv_pitch_input_1->process();
    cv_pitch_input_2->process();
    cv_pitch_input_3->process();
    PROFILE_STOP(p_cv_chord_process);

    /*#ifdef ENABLE_CV_OUTPUT
        if (cv_output_enabled) {
            dac_output.write(0, parameter_manager->getInputForName("LFO sync")->get_normal_value_unipolar()*65535.0);
        }
    #endif*/

    //last_processed_tick = in_ticks;
}

void loop() {
    //return;   // disabling this loop() entirely only improves drift by about 10ms every second, even with ATOMICs disabled.
    uint32_t mics_start = micros();

    // if (Serial) Serial.printf("digitalRead(PIN_BUTTON_A)=%d, digitalRead(PIN_BUTTON_B)=%d, digitalRead(PIN_BUTTON_C)=%d\n", digitalRead(PIN_BUTTON_A), digitalRead(PIN_BUTTON_B), digitalRead(PIN_BUTTON_C));    

    #ifdef USE_TINYUSB
        // Service USB + pending SysEx responses even if config mode is active.
        TinyUSB_Device_Task();
        // usb_midi_tx_queue.drain(usb_midi, g_usbmidi_tx_busy);
        for (uint32_t read_count = 0; read_count < 64 && usb_midi.available(); ++read_count) {
            USBMIDI.read();
        }
        // usb_midi_tx_queue.drain(usb_midi, g_usbmidi_tx_busy);
        // process_pending_sysex_responses();
    #endif
    #ifdef ENABLE_SERIAL_OUTPUT_QUEUE
        foundling::serial_output().drain();
    #endif

    #ifdef UCLOCK_DEBUG_LOGGING
        // Must NOT be inside ATOMIC() — USB Serial requires USB interrupts to drain its TX
        // buffer. The ring buffer is safe here: ISR only advances head, loop() only advances
        // tail, both are volatile uint8_t (single-byte, so reads/writes are inherently atomic).
        uClockDebugLogFlush();
    #endif

    // Drain the MIDI ring buffer first, before any ATOMIC() block.
    // All send*() calls from do_tick (ISR) and ATOMIC() regions enqueue fast into
    // midi_queue rather than blocking on the USB TX FIFO.  Here, outside ATOMIC(),
    // the USB drain ISR (USBCTRL_IRQ) can preempt freely so sends complete without
    // spinning.  This is the only call site for actual USB + DIN hardware sends.
    PROFILE_START(p_midi_drain);
    output_wrapper->drain();
    PROFILE_STOP(p_midi_drain);

    //Serial.println("loop()"); Serial.flush();
    
    //tft_print("MAIN!");
    
    // doing this on the second core means that two Microlidians powered up at the same time won't drift too much
    // however, it causes crashes...
    // we do this with a repeating timer instead now
    // #ifndef PROCESS_USB_ON_SECOND_CORE
    //     #ifdef USE_TINYUSB
    //         ATOMIC()
    //         {
    //             USBMIDI.read();
    //         }
    //     #endif
    // #endif

    #ifdef ENABLE_CLOCK_INPUT_CV
        if (clock_mode == CLOCK_EXTERNAL_CV) {
            uint32_t cv_clock_observed_at_us;
            if (take_cv_clock_tick(cv_clock_observed_at_us))
                clock_receive_external_pulse_at(CLOCK_EXTERNAL_CV, cv_clock_observed_at_us);
        }
    #endif

    ATOMIC()
    {
        ticked = update_clock_ticks();
    }

    #ifdef USE_UCLOCK
        // do_tick is called from interrupt via uClock, so we don't need to do it manually here
        #ifdef USE_UCLOCK_GENERIC
            uClockCheckTime(micros());
        #endif
    #else
        if (ticked) {
            ATOMIC() {
                do_tick(ticks);
            }
        }
    #endif

    #ifdef ENABLE_SCREEN
        static uint32_t last_tick = -1;
        static unsigned long last_drawn;
        /*if (ticked) {         // block updating menu if its currently being updated - works but very high BPMs (like 3000bpm!) have a lot of jitter
            while(locked) {}
            menu->update_ticks(ticks);
            last_tick = ticks;
        }*/
        ATOMIC() 
        {
            if ((ticked || menu_tick_pending) && !is_locked()) {     // don't block, assume that we can make up for the missed tick next loop; much less jitter when at very very high BPMs
                //acquire_lock();
                PROFILE_START(p_menu_update_ticks);
                menu->update_ticks(ticks);
                PROFILE_STOP(p_menu_update_ticks);
                //release_lock();
                last_tick = ticks;
                menu_tick_pending = false;
            } else if (ticked && is_locked()) {
                menu_tick_pending = true;
                //menu->update_ticks(ticks);
                //last_tick = ticks;
            }
        }
    #endif

    ATOMIC()
    {
        if (playing && output_processor->is_enabled()) {
            PROFILE_START(p_output_proc_loop);
            output_processor->loop();
            PROFILE_STOP(p_output_proc_loop);
        }
    }

    // Perform any make_euclid() recomputes that were deferred from the ISR on_tick path.
    // Patterns are fully recomputed here, safely outside the ISR, well before the next step fires.
    #ifdef ENABLE_EUCLIDIAN
    {
        PROFILE_START(p_deferred_recomputes);
        //sequencer->do_deferred_recomputes();
        sequencer->on_loop(ticks);
        PROFILE_STOP(p_deferred_recomputes);
    }
    #endif

    bool skip_non_critical = false;
    // ATOMIC()
    // {
    //     skip_non_critical = (
    //         playing && clock_mode==CLOCK_INTERNAL && last_ticked_at_micros>0
    //         && micros() + loop_average >= last_ticked_at_micros + micros_per_tick
    //     );
    // }

    #ifdef ENABLE_SCREEN
    // Always poll inputs so button durations (esp. long-press) are tracked every
    // loop iteration regardless of skip_non_critical. poll_inputs() is cheap —
    // it just latches pin state into pending vars; dispatch is gated below.
    menu->poll_inputs();
    #endif

    if (!skip_non_critical) {
        // EXPERIMENTAL (2026-04-19): serial RX is outside ATOMIC so USB ISR is not starved
        // during remote viewer frame streaming. REVERT to original ATOMIC block if crashy.
        read_serial_buffer();

        #ifdef ENABLE_SCREEN
        PROFILE_START(p_menu_update_inputs);
        if (!is_locked()) {
            dispatch_serial_commands();
            menu->dispatch_polled_inputs();
        }
        PROFILE_STOP(p_menu_update_inputs);
        #endif

    }
    // NOTE: must be outside the skip_non_critical block so that all loop iterations
    // (including skipped ones) contribute to the rolling average.  If only fast
    // "nothing skipped" loops are sampled, loop_average stays artificially small,
    // which can cause skip_non_critical to remain permanently true after any slow
    // operation (e.g. a preset load), permanently freezing input polling.
    add_loop_length(micros()-mics_start);

    ATOMIC() 
    {
        // if the back button is held down for 4 seconds, do a soft reboot
        #ifdef ENABLE_SCREEN
            if (!pushButtonA.isPressed() && pushButtonB.isPressed() && pushButtonB.currentDuration() >= 4000) {
                //#define AIRCR_Register (*((volatile uint32_t*)(PPB_BASE + 0x0ED0C)))
                //AIRCR_Register = 0x5FA0004;
                reset_rp2040();
            } else if (
                pushButtonA.isPressed() && pushButtonB.isPressed() && pushButtonA.currentDuration() >= 3000 && pushButtonA.currentDuration() >= 4000
            ) {
                reset_upload_firmware();
            }
        #endif
    }

    #ifdef ENABLE_STORAGE
        process_queued_file_output();
    #endif

    //Serial.println("end of loop()"); Serial.flush();
}

