#include "sound.h"
#include "pmm.h"
#include "pic.h"
#include "math.h"
#include "tui.h"
#include "io.h"

volatile u32int sb16_debug_stage = 0;
#define MUSIC_TRACK_COUNT 4

static struct MusicTrack music_tracks[MUSIC_TRACK_COUNT];

u8int volume_master;     
u8int volumes[NUM_NOTES];
u8int notes[NUM_NOTES];  
u8int waves[NUM_NOTES];

u8int major, minor;

u32int dma_physical_address;
u8int *dma_buffer;

static u16int sound_noise_lfsr[NUM_NOTES];

static void sb16_dma_program(void);
static void sound_fill(u8int *dest, u32int count);

const f64 NOTES[NUM_OCTAVES * OCTAVE_SIZE] = { // frequencies for notes C0 to B7
    // O1
    32.703195662574764,
    34.647828872108946,
    36.708095989675876,
    38.890872965260044,
    41.203444614108669,
    43.653528929125407,
    46.249302838954222,
    48.99942949771858,
    51.913087197493056,
    54.999999999999915,
    58.270470189761156,
    61.735412657015416,

    // O2
    65.406391325149571,
    69.295657744217934,
    73.416191979351794,
    77.781745930520117,
    82.406889228217381,
    87.307057858250872,
    92.4986056779085,
    97.998858995437217,
    103.82617439498618,
    109.99999999999989,
    116.54094037952237,
    123.4708253140309,

    // O3
    130.8127826502992,
    138.59131548843592,
    146.83238395870364,
    155.56349186104035,
    164.81377845643485,
    174.61411571650183,
    184.99721135581709,
    195.99771799087452,
    207.65234878997245,
    219.99999999999989,
    233.08188075904488,
    246.94165062806198,

    // O4
    261.62556530059851,
    277.18263097687202,
    293.66476791740746,
    311.12698372208081,
    329.62755691286986,
    349.22823143300383,
    369.99442271163434,
    391.99543598174927,
    415.30469757994513,
    440,
    466.16376151808993,
    493.88330125612413,

    // O5
    523.25113060119736,
    554.36526195374427,
    587.32953583481526,
    622.25396744416196,
    659.25511382574007,
    698.456462866008,
    739.98884542326903,
    783.99087196349899,
    830.60939515989071,
    880.00000000000034,
    932.32752303618031,
    987.76660251224882,

    // O6
    1046.5022612023952,
    1108.7305239074892,
    1174.659071669631,
    1244.5079348883246,
    1318.5102276514808,
    1396.9129257320169,
    1479.977690846539,
    1567.9817439269987,
    1661.2187903197821,
    1760.000000000002,
    1864.6550460723618,
    1975.5332050244986,

    // O7
    2093.0045224047913,
    2217.4610478149793,
    2349.3181433392633,
    2489.0158697766506,
    2637.020455302963,
    2793.8258514640347,
    2959.9553816930793,
    3135.9634878539991,
    3322.437580639566,
    3520.0000000000055,
    3729.3100921447249,
    3951.0664100489994,
};

#define TEST_FREQUENCY 440
#define TEST_DURATION  1
#define SAMPLES_PER_UNIT (SB16_SAMPLE_RATE / 40)        /* 40 units per second at 150 BPM = 551 */

static u32int samples_to_unit;                          // Number of samples per unit of time (1/40th of a second)

volatile u8int sb16_last_write_status = 0;              // Last status read from the SB16 DSP
volatile u32int sb16_write_attempts = 0;                // Number of attempts to write to the SB16 DSP
volatile u8int sb16_write_value = 0;                    // Last value written to the SB16 DSP

static u32int note_step[NUM_OCTAVES * OCTAVE_SIZE];     /* how far the phase moves per sample */
static u32int sound_phase[NUM_NOTES];                   /* was u16int */
static u32int voice_step[NUM_NOTES];                    /* current pitch of each channel */
static bool   voice_active[NUM_NOTES];                  /* false = resting */

static u32int fill_half;                                /* which half to refill next: 0 = first, 1 = second */
static volatile bool music_playing;

// Initialise a music track with the given sequence, length, and channel
static void music_track_setup(
    struct MusicTrack *track,
    const struct Note *sequence,
    u32int length,
    u8int channel
) {
    track->sequence = sequence;
    track->length = length;
    track->position = 0;
    track->ticks_remaining = 0;
    track->channel = channel;
}

static const track_def_t SECTION_CHORUS[MUSIC_TRACK_COUNT] = { // define the chorus section of the song with its tracks
    { CHORUS_MELODY,  CHORUS_MELODY_LENGTH  },     /* channel 0 */
    { CHORUS_BASS,    CHORUS_BASS_LENGTH    },     /* channel 1 */
    { CHORUS_HARMONY, CHORUS_HARMONY_LENGTH },     /* channel 2 */
    { CHORUS_SNARE,   CHORUS_SNARE_LENGTH   },     /* channel 3 */
};

static const track_def_t SECTION_BRIDGE[MUSIC_TRACK_COUNT] = { // define the bridge section of the song with its tracks
    { BRIDGE_MELODY,  BRIDGE_MELODY_LENGTH  },     /* channel 0 */
    { BRIDGE_BASS,    BRIDGE_BASS_LENGTH    },     /* channel 1 */
    { BRIDGE_HARMONY, BRIDGE_HARMONY_LENGTH },     /* channel 2 */
    { BRIDGE_SNARE,   BRIDGE_SNARE_LENGTH   },     /* channel 3 */
};

static const track_def_t *const song[] = { SECTION_CHORUS, SECTION_CHORUS, SECTION_BRIDGE };
static u32int song_index;

// Load a section of the song into the music tracks, setting up each track with its sequence and length
static void music_load_section(const track_def_t *s) {
    for (u32int t = 0; t < MUSIC_TRACK_COUNT; t++)
        music_track_setup(&music_tracks[t], s[t].sequence, s[t].length, t);
}

// Advance the music playback by one tick, updating the active notes and their durations
void music_tick(void) {
    /* section change: all four tracks total 512 units, so checking track 0 is enough */
    if (music_tracks[0].position >= music_tracks[0].length &&
        music_tracks[0].ticks_remaining == 0) {
        song_index = (song_index + 1) % (sizeof(song) / sizeof(song[0]));
        music_load_section(song[song_index]);
    }

    for (u32int t = 0; t < MUSIC_TRACK_COUNT; t++) {
        struct MusicTrack *trk = &music_tracks[t];

        if (trk->ticks_remaining == 0) {
            const struct Note *n = &trk->sequence[trk->position++];

            if (n->note == NOTE_NONE) voice_active[trk->channel] = false;      /* rest */
            else {
                voice_step[trk->channel]   = note_step[n->octave * OCTAVE_SIZE + n->note];
                voice_active[trk->channel] = true;
            }
            trk->ticks_remaining = n->duration;
        }
        trk->ticks_remaining--;
    }
}

// Initialise the music system
void music_init() {
    // Initialise the music tracks with the predefined sequences
    sound_volume(0, 128);   // Set volume for melody channel
    sound_volume(1, 128);   // Set volume for bass channel
    sound_volume(2, 128);   // Set volume for harmony channel
    sound_volume(3, 96);    // Set volume for snare channel

    sound_wave(0, WAVE_TRIANGLE);   /* melody */
    sound_wave(1, WAVE_TRIANGLE);   /* bass */
    sound_wave(2, WAVE_TRIANGLE);   /* harmony */
    sound_wave(3, WAVE_NOISE);      /* snare */

    // Setup the music tracks with their respective sequences and channels

    music_track_setup(
        &music_tracks[0],
        CHORUS_MELODY,
        CHORUS_MELODY_LENGTH,
        0
    );

    music_track_setup(
        &music_tracks[1],
        CHORUS_BASS,
        CHORUS_BASS_LENGTH,
        1
    );

    music_track_setup(
        &music_tracks[2],
        CHORUS_HARMONY,
        CHORUS_HARMONY_LENGTH,
        2
    );

    music_track_setup(
        &music_tracks[3],
        CHORUS_SNARE,
        CHORUS_SNARE_LENGTH,
        3
    );
}

// Update the music tracks, advancing their positions and updating the sound channels accordingly
void sound_note(u8int index, u8int octave, u8int note) {
    notes[index] = (octave << 4) | note;
}

// Set the volume for a specific sound channel
void sound_volume(u8int index, u8int v) {
    volumes[index] = v;
}

// Set the master volume for all sound channels
void sound_master(u8int v) {
    volume_master = v;
}

// Set the waveform for a specific sound channel
void sound_wave(u8int index, u8int wave) {
    waves[index] = wave;
}

// Initialise the sound system
void sound_init() {
    volume_master = 125; // apply master volume, 125 is about half

    for (u8int i = 0; i < NUM_NOTES; i++) {
        volumes[i] = 0;
        notes[i] = (NOTE_NONE); // Set to NOTE_NONE
        waves[i] = WAVE_SQUARE;
        sound_noise_lfsr[i] = (u16int)(0xACE1u ^ (i * 0x1234u)); // Initialize LFSR with a non-zero value for each channel

        if (sound_noise_lfsr[i] == 0) { // Ensure LFSR is not zero
            sound_noise_lfsr[i] = 1;
        }
    }

    for (u32int i = 0; i < NUM_OCTAVES * OCTAVE_SIZE; i++) {
        note_step[i] = (u32int)(NOTES[i] * 4294967296.0 / SB16_SAMPLE_RATE + 0.5);
    } // Precompute the step size for each note based on its frequency and the sample rate, stops notes from coming out flat, old code trunctated the Hz values

    music_init();
}

// Wait for a short period of time
static inline void io_wait(void) {
    outb(0x80, 0);
}

// Reset the Sound Blaster 16 device
bool sb16_reset(void) {
    outb(SB16_DSP_RESET, 1);

    // spam io_wait() to allow a few microseconds of buffer space, gives sb16 times to 'catch up'
    io_wait();
    io_wait();
    io_wait();
    io_wait();

    outb(SB16_DSP_RESET, 0);

    // Wait for DSP response, with timeout
    u32int timeout = 100000;

    while (timeout--) {
        if (inb(SB16_DSP_READ_STAT) & 0x80) {
            u8int response = inb(SB16_DSP_READ);

            return response == 0xAA;
        }
    }

    return false;
}

// Write a value to the Sound Blaster 16 device
bool sb16_write(u8int value) {
    u32int timeout = 100000;

    sb16_write_value = value;
    sb16_write_attempts = 0;

    while (timeout--) {
        sb16_write_attempts++;

        u8int status = inb(SB16_DSP_STATUS);
        sb16_last_write_status = status;

        if (!(status & 0x80)) {
            outb(SB16_DSP_WRITE, value);
            return true;
        }
    }

    return false;
}

// Read a value from the Sound Blaster 16 device
bool sb16_read(u8int *value) {
    u32int timeout = 100000;

    while (timeout--) {
        if (inb(SB16_DSP_READ_STAT) & 0x80) {
            *value = inb(SB16_DSP_READ);
            return true;
        }
    }

    return false;
}

// Get the version of the Sound Blaster 16 device
bool sb16_get_version(u8int *major, u8int *minor) {
    if (!sb16_write(0xE1)) {
        return false;
    }

    if (!sb16_read(major)) {
        return false;
    }

    if (!sb16_read(minor)) {
        return false;
    }

    return true;
}

// Write a command and parameter to the Sound Blaster 16 device
bool sb16_write_command(u8int command, u8int parameter) {
    if (!sb16_write(command)) {
        return false;
    }

    if (!sb16_write(parameter)) {
        return false;
    }

    return true;
}

// Read a value from the Sound Blaster 16 mixer
u8int sb16_mixer_read(u8int reg) {
    outb(SB16_MIXER_ADDR, reg);
    return inb(SB16_MIXER_DATA);
}

// Write a value to the Sound Blaster 16 mixer
void sb16_mixer_write(u8int reg, u8int value) {
    outb(SB16_MIXER_ADDR, reg);
    outb(SB16_MIXER_DATA, value);
}

// Initialise the Sound Blaster 16 device
bool sb16_init() {
    if (!sb16_reset()) {
        // Handle reset failure
        return false;
    }

    if (!sb16_get_version(&major, &minor)) {
        // Handle version retrieval failure
        return false;
    }

    // configure mixer settings, e.g., set master volume, enable channels, etc.
    sb16_mixer_write(0x22, 0xAA); // Set master volume to about 50%
    sb16_mixer_write(0x24, 0xFF); // Enable all channels

    // reports if initialization was successful or not

    return true;
}

// Start playback of the Sound Blaster 16 device
bool sb16_start_playback(void) {
    serial_write("[DEBUG] Entered sb16_start_playback\n");
    u16int count = DMA_BUFFER_SIZE / 2 - 1; // The count is the number of samples to play, which is half the buffer size minus 1 because the SB16 expects a zero-based count

    if (!sb16_set_sample_rate(SB16_SAMPLE_RATE)) {
        serial_write("[FAIL] Sample rate\n");
        return false;
    }

    if (!sb16_write(SB16_DSP_SPEAKER_ON)) {
        serial_write("[FAIL] Speaker on\n");
        return false;
    }

    outb(DMA_MASK, DMA_CHANNEL);

    if (!sb16_write(SB16_DSP_DMA8_AUTO_OUT)) {
        serial_write("[FAIL] DMA playback command\n");
        return false;
    }

    if (!sb16_write(SB16_PCM_MODE)) {
        serial_write("[FAIL] PCM mode\n");
        return false;
    }

    if (!sb16_write((u8int)(count & 0xFF))) {
        serial_write("[FAIL] Count low\n");
        return false;
    }

    if (!sb16_write((u8int)(count >> 8))) {
        serial_write("[FAIL] Count high\n");
        return false;
    }

    serial_write("[PASS] sb16_start_playback worked\n");
    return true;
}

// Free the DMA buffer allocated for Sound Blaster 16 playback
bool sb16_dma_init(void) {
    // Allocate a DMA buffer
    dma_buffer = (u8int *)pmm_alloc_dma_frames(DMA_PAGE_COUNT);

    if (!dma_buffer) {
        return false;
    }

    // Get the physical address of the DMA buffer
    dma_physical_address = (u32int)dma_buffer;

    if ((dma_physical_address & 0xFFFF) + DMA_BUFFER_SIZE > 0x10000) {
        sb16_dma_free();
        return false;
    }

    // Mask DMA channel 1
    outb(DMA_MASK, 0x04 | DMA_CHANNEL);

    // Set DMA mode
    outb(DMA_MODE, 0x59 | DMA_CHANNEL);

    // Set address
    outb(DMA_CLEAR_FF, 0x00);
    outb(DMA_ADDR, (u8int)(dma_physical_address & 0xFF));
    outb(DMA_ADDR, (u8int)((dma_physical_address >> 8) & 0xFF));

    // Set transfer count
    outb(DMA_CLEAR_FF, 0x00);
    outb(DMA_COUNT, (u8int)((DMA_BUFFER_SIZE - 1) & 0xFF));
    outb(DMA_COUNT, (u8int)(((DMA_BUFFER_SIZE - 1) >> 8) & 0xFF));

    // Set page
    outb(DMA_PAGE, (u8int)(dma_physical_address >> 16));

    for (u32int i = 0; i < DMA_BUFFER_SIZE; i++) { // Initialize the DMA buffer to silence (0x80 for 8-bit unsigned audio)
        dma_buffer[i] = 0x80;
    }

    sb16_dma_program(); // Program the DMA controller for playback

    return true;
}

// Free the DMA buffer allocated for Sound Blaster 16 playback
void sb16_dma_free(void) {
    if (dma_buffer) {
        pmm_free_dma_frames((u32int)dma_buffer, DMA_PAGE_COUNT);
        dma_buffer = NULL;
        dma_physical_address = 0;
    }
}

bool sb16_set_sample_rate(u16int rate) {
    if (!sb16_write(SB16_DSP_SET_OUTPUT_RATE))
        return false;

    if (!sb16_write((u8int)(rate >> 8)))
        return false;

    if (!sb16_write((u8int)(rate & 0xFF)))
        return false;

    return true;
}

// Handle the Sound Blaster 16 interrupt, refill the DMA buffer, and restart playback
static void sb16_dma_program(void) {
    outb(DMA_MASK, 0x04 | DMA_CHANNEL); // Mask the DMA channel
    outb(DMA_MODE, 0x59 | DMA_CHANNEL); // Set the DMA mode for auto-initialize and single-cycle transfer
    outb(DMA_CLEAR_FF, 0x00); // Clear the flip-flop
    outb(DMA_ADDR, (u8int)(dma_physical_address & 0xFF)); // Write the address low
    outb(DMA_ADDR, (u8int)((dma_physical_address >> 8) & 0xFF)); // Write the address high
    outb(DMA_CLEAR_FF, 0x00); // Clear the flip-flop again
    outb(DMA_COUNT, (u8int)((DMA_BUFFER_SIZE - 1) & 0xFF)); // Write count low
    outb(DMA_COUNT, (u8int)(((DMA_BUFFER_SIZE - 1) >> 8) & 0xFF)); // Write count high
    outb(DMA_PAGE, (u8int)(dma_physical_address >> 16)); // Write the page
}

// Generate a test tone for the Sound Blaster 16 device 
static int sound_wave_sample(
    u8int channel,
    u8int wave,
    u16int phase
) {
    switch (wave) {
        case WAVE_SQUARE: // Generate a square wave sample
            return phase < 32768 ? 64 : -64;

        case WAVE_TRIANGLE: // Generate a triangle wave sample
            if (phase < 32768) {
                return -64 + ((int)phase * 128 / 32768);
            } else {
                return 64 - ((int)(phase - 32768) * 128 / 32768);
            }

        case WAVE_SIN: { // Generate a sine wave sample
            int x = phase < 32768u
                ? (int)phase
                : (int)phase - 65536;

            int abs_x = x < 0 ? -x : x;

            return (x * (32768 - abs_x)) / 4194304;
        }
        case WAVE_NOISE: {  // Generate a noise sample using a linear feedback shift register (LFSR)
            u16int feedback = (
                sound_noise_lfsr[channel] ^
                (sound_noise_lfsr[channel] >> 2) ^
                (sound_noise_lfsr[channel] >> 3) ^
                (sound_noise_lfsr[channel] >> 5)
            ) & 1u;

            sound_noise_lfsr[channel] =
                (sound_noise_lfsr[channel] >> 1) |
                (feedback << 15);

            return (sound_noise_lfsr[channel] & 1u) ? 64 : -64;
        }

        default:
            return 0;
    }
}

// Render the sound buffer for the Sound Blaster 16 device
void sound_render_buffer(void) {
    if (dma_buffer == NULL) {
        return;
    }

    u8int encoded_note = notes[0];

    u8int octave = encoded_note >> 4;
    u8int note = encoded_note & 0x0F;

    // Validate octave and note values
    if (octave >= NUM_OCTAVES || note > NOTE_NONE) {
        return;
        }

    if (note == NOTE_NONE) {
        for (u32int i = 0; i < DMA_BUFFER_SIZE; i++) {
            dma_buffer[i] = 0x80;
        }
        return;
    }

    // Calculate the frequency for the given note and octave
    u32int note_index = (octave * OCTAVE_SIZE) + note;
    u32int frequency = (u32int)NOTES[note_index];

    u32int phase_step =
        (frequency * 65536u) / SB16_SAMPLE_RATE;

    // Render the sound buffer with the calculated frequency and volume
    for (u32int i = 0; i < DMA_BUFFER_SIZE; i++) {
        sound_phase[0] += phase_step;

        int amplitude = sound_wave_sample(
            0,
            waves[0],
            sound_phase[0]
        );

        amplitude = (amplitude * volumes[0]) / 255;
        amplitude = (amplitude * volume_master) / 255;

        dma_buffer[i] = (u8int)(128 + amplitude);
    }
}


static void sound_fill(u8int *dest, u32int count) {
    for (u32int i = 0; i < count; i++) {
        if (++samples_to_unit >= SAMPLES_PER_UNIT) { samples_to_unit = 0; music_tick(); }

        int mix = 0;
        for (u8int ch = 0; ch < MUSIC_TRACK_COUNT; ch++) {
            if (!voice_active[ch]) continue;
            sound_phase[ch] += voice_step[ch];
            int s = sound_wave_sample(ch, waves[ch], (u16int)(sound_phase[ch] >> 16));
            mix += (s * (int)volumes[ch]) >> 8;          /* shifts, not /255: much cheaper */
        }
        mix = (mix * (int)volume_master) >> 8;
        if (mix >  127) mix =  127;                      /* clamp before the cast */
        if (mix < -128) mix = -128;
        dest[i] = (u8int)(128 + mix);                    /* 128 = silence for unsigned 8-bit */
    }
}

// Handle the Sound Blaster 16 interrupt, refill the DMA buffer, and restart playback
void sound_blaster_irq_handler(void) {
    inb(SB16_DSP_READ_STAT);                          /* acknowledge, so the card keeps going */
    if (music_playing && dma_buffer) {
        sound_fill(dma_buffer + fill_half * (DMA_BUFFER_SIZE / 2), DMA_BUFFER_SIZE / 2);
        fill_half ^= 1;                               /* next interrupt refills the other half */
    }
    pic_acknowledge(5);
}

// Start playing music, initialising the music system and filling the DMA buffer for playback
void music_play(void) {
    if (music_playing) return;
        for (u8int ch = 0; ch < MUSIC_TRACK_COUNT; ch++) {
            sound_phase[ch] = 0;
            voice_step[ch] = 0;
            voice_active[ch] = false;
        }
    samples_to_unit = 0;
    song_index = 0;
    music_load_section(song[0]);
    music_tick();                                   // load the first notes now
    sound_fill(dma_buffer, DMA_BUFFER_SIZE);        // fill the whole buffer for the first time
    fill_half = 0;
    sb16_dma_program();
    music_playing = true;
    sb16_start_playback();
}

// Stop playing music, halting the DMA transfer and turning off the speaker
void music_stop(void) {
    music_playing = false;                          /* first, so the handler stops filling */
    sb16_write(0xD0);                               /* halt the 8-bit DMA transfer */
    sb16_write(SB16_DSP_SPEAKER_OFF);
    outb(DMA_MASK, 0x04 | DMA_CHANNEL);             /* mask the DMA channel */
}