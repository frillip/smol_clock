/*
 * Smol Clock V2+: disciplines the T2/T3 epoch timer, and with it the OC1
 * epoch output, to the best available time source, shows local time on the
 * tubes and reports every second to the ESP32 and the console.
 *
 * Where things are: the task list below and timing/scheduler.h; source selection
 * and time of day in sync/ (sync/sync.h); the timing hardware and control
 * loop in timing/ (timing/timing_config.h); the GNSS receiver link in gnss/
 * (gnss/gnss.h); the ESP32 link in esp/ (esp/esp_link.h, SML protocol); the
 * tubes in ui/display.h and local time in ui/timezone.h; the I2C bus and the
 * RTC in drivers/ (drivers/i2c1.h, drivers/pcf8563.h), and the RTC as a time
 * source, kept set, in sync/source_rtc.h; the light sensor in
 * drivers/veml6040.h and automatic brightness in ui/brightness.h; the settings, and keeping them in
 * flash, in settings/ (settings/settings.h, drivers/flash.h).
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include "platform/format.h" // our printf (format.h: the library's is slow)

#include "console/console.h"
#include "platform/time_ms.h"
#include "console/debug.h"
#include "console/print_queue.h"
#include "../common/boot_layout.h"
#include "drivers/boot_image.h"
#include "drivers/buzzer.h"
#include "drivers/flash.h"
#include "drivers/i2c1.h"
#include "drivers/pcf8563.h"
#include "drivers/veml6040.h"
#include "drivers/bme280.h"
#include "drivers/uart1.h"
#include "esp/esp_link.h"
#include "esp/esp_report.h"
#include "esp/spl_writer.h"
#include "gnss/gnss.h"
#include "menu/menu.h"
#include "platform/boot.h"
#include "platform/fault.h"
#include "platform/system.h"
#include "settings/settings.h"
#include "sync/osc_k.h"
#include "sync/osc_ntp.h"
#include "sync/source_ntp.h"
#include "sync/source_rtc.h"
#include "sync/sync.h"
#include "sync/sync_report.h"
#include "sync/sync_tuning.h"
#include "timing/epoch_control.h"
#include "timing/scheduler.h"
#include "timing/timing.h"
#include "timing/timing_report.h"
#include "ui/alarm.h"
#include "ui/beeps.h"
#include "ui/brightness.h"
#include "ui/controls.h"
#include "ui/display.h"
#include "ui/timezone.h"

// Full diagnostics, once a minute each, in different epochs, late in the
// second: they use printf, which costs ~1.5 ms a call here (70-80 ms a
// report), so they stay clear of the epoch work and the GNSS burst that
// follows each navigation solution. The per-epoch lines use console/text.h.
// Which are printed is up to console/debug.h.
#define REPORT_SLOT            600U
#define FULL_REPORT_EPOCHS     60U
#define SCHEDULER_REPORT_EPOCH 15U // ... at this epoch of each minute
#define GNSS_REPORT_EPOCH      30U
#define SYNC_REPORT_EPOCH      45U
#define TUNING_REPORT_EPOCH    55U

// ---- The task list --------------------------------------------------------
// Periodic tasks keep their phase on the epoch timeline; slot tasks run at a
// fixed point in every epoch. See timing/scheduler.h.

// The UART2 ring holds ~44 ms of GNSS data at 115200, the UART1 ring ~22 ms
// of ESP data.
static SchedulerTask every_10ms = SCHEDULER_EVERY("10 ms", 10U);
// After the epoch pulse has closed the tube drivers' latch.
static SchedulerTask display_load = SCHEDULER_AT_SLOT("display load", DISPLAY_LOAD_SLOT);
// The full reports, clear of the epoch work and the GNSS burst.
static SchedulerTask minute_report = SCHEDULER_AT_SLOT("minute report", REPORT_SLOT);
// Settings and the time zone schedule to flash, late in the second.
static SchedulerTask settings_store = SCHEDULER_AT_SLOT("settings store", SETTINGS_STORE_SLOT);
// The epoch's work, started by timing_snapshot(): timed only.
static SchedulerTask epoch_work = SCHEDULER_SECTION("epoch");
// A piece of a long printout (console/print_queue.h).
static SchedulerTask print_work = SCHEDULER_SECTION("print");

// The GNSS receiver link, with the latest PPS edge for labelling: as
// watched, so labelling carries on whatever the capture is routed to.
static void service_gnss(void)
{
    GnssPpsReference reference;
    PpsEdge edge;

    pps_monitor_edge(PPS_INPUT_GNSS, &edge);
    reference.sequence = edge.sequence;
    reference.observed_ms = edge.observed_ms;
    reference.valid = edge.valid;
    gnss_service(scheduler_now_ms(), reference);
}


// The clock's time, for the RTC's printed offset.
static Pcf8563Reference rtc_reference(void)
{
    const SyncStatus *status = sync_status();
    Pcf8563Reference reference;

    reference.utc_seconds = status->time.utc_seconds;
    reference.known = status->time.known;
    return reference;
}


// Writing flash stops the CPU for up to ~25 ms (drivers/flash.h): only well
// before the next epoch, with nothing on the I2C bus and the RTC source not
// timing reads or a release. The GNSS burst and the ESP's per-second
// messages are over by this slot.
static bool flash_quiet(void)
{
    return scheduler_slot() <= SETTINGS_STORE_LAST_SLOT && i2c1_idle() &&
           source_rtc_state()->activity == SOURCE_RTC_IDLE;
}


// The SPL writer's flash window: the same quiet time, from the settings
// store's slot to its last, each time the 10 ms task comes round in it.
static bool flash_window(void)
{
    return scheduler_slot() >= SETTINGS_STORE_SLOT && flash_quiet();
}


// ---- The SPL writer's port (esp/spl_writer.h) ------------------------------

static bool spl_erase(uint32_t address)
{
    return flash_spl_erase_page(address) == FLASH_OK;
}


static bool spl_write(uint32_t address, uint32_t first, uint32_t second)
{
    return flash_spl_write(address, first, second) == FLASH_OK;
}


static void spl_app(SplWriterApp *app)
{
    app->reset_cause = system_reset_cause();
    app->attempts = boot_attempts();
    app->boot = boot_path();
    app->trials = boot_trials();
    app->healthy_s = boot_healthy_s();
    app->save_pending = settings_save_pending();
}


static SplWriterPort spl_port = {flash_read_instruction, spl_erase,  spl_write,
                                 NULL,                   esp_link_send_boot, spl_app,
                                 boot_new_spl};

// The alarm dot follows the alarm, and its changes are printed with
// DEBUG_EVENTS.
static void report_alarm(void)
{
    static AlarmState reported = ALARM_OFF;
    AlarmState state = alarm_state();

    display_set_alarm_dot(alarm_is_set());
    if (state != reported)
    {
        reported = state;
        if (debug_enabled(DEBUG_EVENTS))
        {
            printf("Alarm: %s\r\n", alarm_state_name(state));
        }
    }
}


// The ESP, for the menu: its commands, STAT-NET and STAT-UPDATE.
static const MenuEsp menu_esp = {esp_link_request, esp_link_net, esp_link_update,
                                 esp_link_is_sml};

// The receiver's aiding, for the menu's AId.
static bool menu_aid_automatic(void)
{
    return gnss_state()->aid.automatic;
}


static void menu_set_aid_automatic(bool on)
{
    (void)gnss_aid_command(on ? GNSS_AID_ON : GNSS_AID_OFF, scheduler_now_ms());
}


static const MenuGnss menu_gnss = {menu_aid_automatic, menu_set_aid_automatic};

/* The button and the switch, debounced. The switch arms the alarm, and a
 * press while it sounds stops it and does nothing else. In the menu, the
 * menu times the presses itself. On the clock, a click for each press; a
 * short one shows the next display mode, a long one opens the menu. Each
 * press and switch change is printed with DEBUG_EVENTS. */
static void service_controls(void)
{
    static uint32_t presses;
    static uint32_t switch_changes;
    static bool was_down;
    static bool spent;      // this press stopped the alarm
    static bool menu_press; // ... or began in the menu: the clock ignores it
    uint32_t now_ms = scheduler_now_ms();
    uint32_t count;
    uint32_t epoch;
    uint16_t slot;
    ControlsPress press;
    bool down;
    bool new_press;

    controls_service(now_ms, UI_BUTTON_IS_PRESSED(), UI_SWITCH_IS_ON());
    alarm_set_switch(controls_switch_on());
    down = controls_button_down();
    if (down && !was_down)
    {
        spent = alarm_press();
        menu_press = menu_is_open();
    }
    was_down = down;
    press = controls_press(&count);
    new_press = count != presses;
    presses = count;
    epoch_timer_position(&epoch, &slot);
    menu_service(now_ms, down && !spent, epoch, slot);
    if (new_press && !spent && !menu_press && !menu_is_open())
    {
        beeps_button();
        if (press == CONTROLS_SHORT)
        {
            display_cycle();
        }
        else if (press == CONTROLS_LONG)
        {
            menu_open(now_ms); // ignores this press until it is released
        }
    }
    if (new_press && debug_enabled(DEBUG_EVENTS))
    {
        printf("Button: %s\r\n", controls_press_name(press));
    }
    if (controls_switch_changes() != switch_changes)
    {
        switch_changes = controls_switch_changes();
        if (debug_enabled(DEBUG_EVENTS))
        {
            printf("Switch: %s\r\n", controls_switch_on() ? "ON" : "OFF");
        }
    }
    report_alarm();
}


// The chimes and the alarm, at the start of the second that has just
// begun: local time, as the display shows it.
static void sound_epoch(void)
{
    const SyncTime *time = &sync_status()->time;
    TimezoneOffset zone;
    uint32_t local;

    timezone_offset_at(time->utc_seconds, &zone);
    local = time->utc_seconds + (uint32_t)zone.offset_s;
    alarm_epoch(time->known, local);
    beeps_epoch(time->known, time->leap_second, local);
}


// The time of day for the display, as the synchroniser keeps it.
static void prepare_display(void)
{
    const SyncStatus *status = sync_status();
    DisplayClock clock;

    clock.known = status->time.known;
    clock.synchronised = sync_is_synchronised();
    clock.utc_seconds = status->time.utc_seconds;
    clock.leap_second = status->time.leap_second;
    clock.leap = status->time.leap;
    clock.uncertainty_ns = 0;
    clock.uncertainty_valid = sync_uncertainty(&clock.uncertainty_ns);
    display_prepare(&clock);
}


// Once per epoch, 1 ms after it: measure, steer, label the second, tell the
// ESP, render the next second, and report.
// The oscillator's temperature coefficient (osc_k.h): a fit of the loop's
// blocks when due (a few ms of soft floating point, once in 4 h), in the
// epoch's quiet slot; and osc_ntp's estimate re-referred when it changes
// (learnt, or set by hand through esp_link).
static void learn_k(void)
{
    const SyncTime *time = &sync_status()->time;
    uint8_t count;
    uint8_t first;
    uint32_t closed;
    const OscKBlock *ring = epoch_control_mean_ring(&count, &first, &closed);
    int32_t old_x10;
    int32_t new_x10;

    osc_k_window(ring, EPOCH_MEAN_RING_BLOCKS, first, count, closed, time->known,
                 time->utc_seconds);
    if (osc_k_take_change(&old_x10, &new_x10))
    {
        osc_ntp_k_changed(old_x10, new_x10);
    }
}


static void run_epoch(const TimingSnapshot *snapshot)
{
    SyncUpdate update;
    uint32_t bound_ns;

    // The watchdog fed: the epoch timer and the main loop are both going.
    fault_epoch(scheduler_epoch());
    boot_service(scheduler_epoch()); // healthy running: the boot-loop guard's count zeroed
    source_rtc_set_oscillator(kalman_phase_q16(&epoch_control_state()->pps_kf));
    {
        // NTP holdover: the oscillator as measured against NTP (osc_ntp.h).
        int32_t hold_q16 = 0;
        bool hold = osc_ntp_hold_q16(scheduler_now_ms(), &hold_q16);

        epoch_control_set_hold(hold, hold_q16);
    }
    {
        // GNSS holdover: the board temperature now (the coefficient's
        // effect of it, osc_k.h).
        int32_t centic = 0;
        bool known = osc_ntp_temperature_now(scheduler_now_ms(), &centic);

        epoch_control_set_temperature(known, centic);
    }
    // Holdover checked against NTP at each of its updates, when confirmed.
    sync_set_ntp_check(osc_ntp_esp_confirmed(scheduler_now_ms()), source_ntp_state()->updates);
    settings_epoch_time(sync_status()->time.known, sync_status()->time.utc_seconds);
    update = sync_update(snapshot, epoch_timer_ms());
    sound_epoch();
    esp_link_epoch(snapshot, &update, epoch_timer_ms());
    if (!sync_uncertainty(&bound_ns))
    {
        bound_ns = SYNC_BOUND_NONE;
    }
    source_rtc_epoch(snapshot, &sync_status()->time, sync_is_synchronised(), bound_ns);
    {
        // Aiding the receiver, when due: this epoch's UTC and bound, 1 ms
        // after its edge (gnss_aid.h). And a new position record to keep.
        const SyncTime *time = &sync_status()->time;
        SML_TIME_LEAP_PAYLOAD link_leap;
        GnssAidClock aid_clock;
        GnssAidRecord record;

        aid_clock.time_known = time->known;
        aid_clock.leap_second = time->leap_second;
        aid_clock.utc_seconds = time->utc_seconds;
        aid_clock.bound_valid = bound_ns != SYNC_BOUND_NONE;
        aid_clock.bound_ns = bound_ns;
        aid_clock.tai_known =
            esp_link_leap(&link_leap) && (link_leap.flags & SML_LEAP_VALID) != 0U;
        aid_clock.tai_minus_utc_s = aid_clock.tai_known ? link_leap.tai_utc_s : 0;
        gnss_aid_epoch(&aid_clock, epoch_timer_ms());
        if (gnss_take_aid_record(&record))
        {
            settings_aid_record_save(&record);
        }
    }
    prepare_display();
    menu_epoch();
    sync_tuning_epoch(snapshot, &update);

    if (debug_enabled(DEBUG_TIMING))
    {
        timing_report_epoch(snapshot, &update.loop);
    }
    if (debug_enabled(DEBUG_GNSS))
    {
        gnss_print_edge(snapshot->monitor.inputs[PPS_INPUT_GNSS].sequence, epoch_timer_ms());
    }
    if (debug_enabled(DEBUG_NTP))
    {
        source_ntp_print_epoch(snapshot, epoch_timer_ms());
    }
    if (debug_enabled(DEBUG_SYNC | DEBUG_EVENTS))
    {
        sync_report_transition(&update);
    }
    if (debug_enabled(DEBUG_SYNC))
    {
        sync_report_epoch(&update);
    }
    if (debug_enabled(DEBUG_SOURCES))
    {
        sync_report_sources();
    }
}


// One of the full reports, by the epoch's place in the minute.
/*
 * The slowest print step since the last report: its time, what it wrote
 * and in how many write() calls (one per character would say the C library
 * hands output over a byte at a time), and which step (its address, from
 * the map file, and its argument: a section or part number).
 */
typedef struct
{
    uint32_t ms;
    uint32_t bytes;
    uint32_t calls;
    PrintStep step;
    uint16_t arg;
} SlowStep;

static SlowStep slowest;

static void run_print_step(void)
{
    uint32_t started = epoch_timer_ms();
    uint32_t bytes, calls, bytes_after, calls_after, ms;

    console_counts(&bytes, &calls);
    if (!print_queue_service(scheduler_now_ms(), uart1_tx_free() >= PRINT_QUEUE_ROOM))
    {
        return;
    }
    console_push(); // the step's last partial line counted with it
    ms = time_ms_elapsed(epoch_timer_ms(), started);
    if (ms >= slowest.ms)
    {
        console_counts(&bytes_after, &calls_after);
        slowest.ms = ms;
        slowest.bytes = bytes_after - bytes;
        slowest.calls = calls_after - calls;
        slowest.step = print_queue_stats()->last;
        slowest.arg = print_queue_stats()->last_arg;
    }
}


static void scheduler_step(uint32_t now_ms, uint16_t arg, bool verbose)
{
    (void)now_ms;
    (void)arg;
    (void)verbose;
    scheduler_print();
    printf("  slowest print step: %lu ms, %lu bytes in %lu writes (step 0x%04X, %u)\r\n",
           (unsigned long)slowest.ms, (unsigned long)slowest.bytes, (unsigned long)slowest.calls,
           (unsigned)(uintptr_t)slowest.step, (unsigned)slowest.arg);
    memset(&slowest, 0, sizeof(slowest));
}


static void gnss_step(uint32_t now_ms, uint16_t arg, bool verbose)
{
    (void)arg;
    gnss_print(now_ms, verbose);
}


// The minute's full report, a module per step, each queueing the next.
static void full_report_step(uint32_t now_ms, uint16_t item, bool verbose)
{
    switch (item)
    {
        case 0: (void)sync_report_queue(verbose); break;
        case 1: display_print(); break;
        case 2: timezone_print(sync_status()->time.utc_seconds, verbose); break;
        case 3:
            pcf8563_print(now_ms, rtc_reference(), verbose);
            source_rtc_print(verbose);
            break;
        case 4:
            veml6040_print(now_ms, verbose);
            bme280_print(now_ms, verbose);
            break;
        case 5:
            brightness_print(verbose);
            controls_print(verbose);
            alarm_print(verbose);
            break;
        case 6: i2c1_print(); break;
        case 7: esp_link_print(); return; // the last
        default: return;
    }
    (void)print_queue_add(full_report_step, (uint16_t)(item + 1U), verbose);
}


static void report_minute(void)
{
    uint32_t minute_epoch = scheduler_epoch() % FULL_REPORT_EPOCHS;

    if (minute_epoch == TUNING_REPORT_EPOCH && debug_enabled(DEBUG_TUNING))
    {
        sync_tuning_print();
    }
    if (!debug_enabled(DEBUG_MINUTE))
    {
        return;
    }
    if (minute_epoch == SCHEDULER_REPORT_EPOCH)
    {
        (void)print_queue_add(scheduler_step, 0, true);
    }
    if (minute_epoch == GNSS_REPORT_EPOCH)
    {
        (void)print_queue_add(gnss_step, 0, true);
    }
    if (minute_epoch == SYNC_REPORT_EPOCH)
    {
        // In full (these are diagnostics), a piece per pass.
        (void)print_queue_add(full_report_step, 0, true);
    }
}


int main(void)
{
    PpsCaptureSync capture_sync;

    system_init();
    console_init(FCY);
    esp_link_init();
    printf("\033[2J\033[1;1H");
    esp_report_print_system(false); // the version and why the PIC (re)started, and a fault

    debug_init();
    sync_init();
    sync_tuning_init();
    osc_ntp_init();
    osc_k_init(); // before the settings: they restore it
    timing_init(&capture_sync);
    gnss_init(FCY, epoch_timer_ms());
    // The RTC: its reads stamped on the capture timebase, so the RTC source
    // can place its second against the epoch. The light sensor on the same
    // bus.
    i2c1_init();
    i2c1_set_stamp_clock(pps_capture_timebase);
    pcf8563_init(epoch_timer_ms());
    veml6040_init();
    bme280_init();
    source_rtc_init();
    timezone_init();
    display_init();
    brightness_init();
    controls_init();
    buzzer_init();
    beeps_init();
    alarm_init();
    menu_init(&menu_esp);
    menu_set_gnss(&menu_gnss);
    // The settings and the time zone schedule kept in flash, applied to the
    // modules above. Erases and writes are timed on the capture timebase,
    // and the epoch timer's slots put right after each.
    if (!flash_init())
    {
        printf("Flash: the settings pages are not at 0x%05lX: nothing can be saved\r\n",
               (unsigned long)FLASH_STORE_BASE);
    }
    flash_set_clock(pps_capture_timebase);
    flash_set_resume_hook(epoch_timer_resume);
    settings_init();
    {
        // The receiver's last good position, for aiding (gnss_aid.h).
        GnssAidRecord record;

        (void)settings_aid_record(&record); // none: no position, aiding on
        gnss_set_aid_record(&record);
    }
    // The SPL's pages, for the ESP's SPL update; the IPL's CRC-32 service
    // when the IPL is there (without it 0x000200 is not code).
    {
        BootIpl ipl;

        boot_image_ipl(&ipl);
        spl_port.crc32 = ipl.present ? ipl_crc32_flash : NULL;
    }
    spl_writer_init(&spl_port);
    // Now the saved debug mask is in force.
    timing_report_sync(&capture_sync, debug_enabled(DEBUG_TIMING));
    settings_print_start(debug_enabled(DEBUG_EVENTS));
    scheduler_set_task_hook(fault_task);
    scheduler_init();
    // From here the watchdog is fed every epoch (run_epoch()).
    watchdog_start();

    while (1)
    {
        TimingSnapshot snapshot;

        scheduler_pass();

        // Every pass. The status LED is lit for the 100 ms epoch pulse: a
        // heartbeat on the second. The epoch interrupt lights it, so its
        // rising edge also marks the interrupt's latency on a scope.
        STATUS_LED_SET(DISPLAY_LATCH_OC_GET_VALUE());

        // Every pass: the RTC's reads are taken as they finish, so a search
        // for its second (and the timed release of an aligned write) is not
        // held to the 10 ms tasks.
        (void)pcf8563_service(scheduler_now_ms());
        if (pcf8563_report_due() && (source_rtc_take_set() || debug_enabled(DEBUG_RTC)))
        {
            pcf8563_print(scheduler_now_ms(), rtc_reference(), false);
        }
        source_rtc_poll();
        // The light sensor leaves the bus to the RTC source while it is
        // searching or timing a release.
        veml6040_set_auto_read(source_rtc_state()->activity == SOURCE_RTC_IDLE);
        (void)veml6040_service(scheduler_now_ms());
        if (veml6040_report_due() && debug_enabled(DEBUG_EVENTS))
        {
            veml6040_print(scheduler_now_ms(), false);
        }
        // The BME280 likewise.
        bme280_set_auto_read(source_rtc_state()->activity == SOURCE_RTC_IDLE);
        if (bme280_service(scheduler_now_ms()))
        {
            const Bme280Status *env = bme280_status();

            osc_ntp_temperature(env->reading.temperature_valid, env->reading.temperature_centic,
                                scheduler_now_ms());
            settings_oscillator_temperature(env->reading.temperature_valid,
                                            env->reading.temperature_centic);
        }
        if (bme280_report_due() && debug_enabled(DEBUG_EVENTS))
        {
            bme280_print(scheduler_now_ms(), false);
        }

        // Every epoch, at the measurement slot (set by the T4 scheduler
        // interrupt, so the captures of the epoch are read together).
        if (timing_snapshot(&snapshot))
        {
            scheduler_section(&epoch_work);
            run_epoch(&snapshot);
        }
        // Every pass, after the epoch's frame is prepared: SSMM's hundredths.
        display_tick(epoch_timer_slot());

        if (scheduler_due(&every_10ms))
        {
            service_gnss();
            esp_link_service(scheduler_now_ms());
            spl_writer_service(scheduler_epoch(), flash_window());
            source_ntp_service(scheduler_now_ms());
            i2c1_service(scheduler_now_ms());
            brightness_service();
            service_controls();
        }

        if (scheduler_due(&display_load))
        {
            display_service();
        }

        if (scheduler_due(&minute_report))
        {
            report_minute();
        }

        if (scheduler_due(&settings_store))
        {
            learn_k();
            // Not while the SPL writer is erasing, committing or confirming.
            settings_service(scheduler_epoch(), flash_quiet() && !spl_writer_owns_flash());
        }

        // A piece of a long printout (SHOW, the minute's full report), last
        // in the pass, while the TX ring has room for it.
        if (print_queue_busy())
        {
            scheduler_section(&print_work);
            run_print_step();
        }
        // Text printed this pass without a line end (console.h).
        console_push();
    }
}
