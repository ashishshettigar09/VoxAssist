/*
 * ============================================================================
 * VoxAssist - NXP FRDM-MCXW71 Assistive Audio & BLE Companion Firmware
 * Target Microcontroller: NXP FRDM-MCXW71 (ARM Cortex-M33 @ 96 MHz, BLE 5.3)
 * Framework: MCUXpresso SDK with NXP Wireless BLE Host Stack
 * ============================================================================
 *
 * HARDWARE INTERFACES CONFIGURED:
 * 1. 3.5mm Female AUX Connector (Audio/Mic In & Push-to-Talk):
 *    - Tip (Audio Left/Mono In) -> PTA16 (ADC0 Channel 0 / Arduino A0)
 *    - Ring 1 (Audio Right In / Aux Detect) -> PTA21 (GPIO / Arduino D2 with pull-up)
 *    - Ring 2 (Ground) -> GND
 *    - Sleeve (Mic / PTT Button) -> PTB0 (GPIO / Arduino D4 with pull-up)
 *
 * 2. Speaker & Audio Output:
 *    - Speaker Audio Out -> PTB1 (Arduino D3) for melody/tone generation
 *    - Amplifier Mute/Shutdown -> PTB2 (Arduino D5)
 *    - Target: 8 Ohm, 1W - 2W micro-speaker
 *
 * 3. Bluetooth Low Energy (BLE 5.3):
 *    - Advertising Name: "FRDM-MCXW71-VOX"
 *    - Service: Wireless UART Service (UUID: 128-bit)
 *    - Char Audio/Command: Notify & Write Without Response
 * ============================================================================
 */

#include "app.h"
#include "app_conn.h"
#include "fsl_os_abstraction.h"
#include "fsl_common.h"
#include "fsl_gpio.h"
#include "fsl_port.h"
#include "fsl_lpadc.h"
#include "fsl_tpm.h"
#include "fsl_clock.h"
#include "board.h"
#include "pin_mux.h"
#include "clock_config.h"
#include "wireless_uart.h"
#include "FunctionLib.h"
#include "parity_kws_model.h"
#include "test_audio_vector.h"
#include "disconnected_voice.h"
#include <stdio.h>

#if defined(gAppLowpowerEnabled_d) && (gAppLowpowerEnabled_d > 0)
#include "PWR_Interface.h"
#endif

/*******************************************************************************
 * Hardware Pin Definitions for FRDM-MCXW71
 ******************************************************************************/
/* Female AUX Connector Pins */
#define AUX_ADC_BASE             ADC0
#define AUX_ADC_USER_CHANNEL     0U               /* ADC0_CH0 on PTA16 (Arduino A0) */
#define AUX_ADC_PORT             PORTA
#define AUX_ADC_PIN              16U

#define AUX_JACK_DETECT_PORT     PORTA            /* PTA21 (Arduino D2) */
#define AUX_JACK_DETECT_GPIO     GPIOA
#define AUX_JACK_DETECT_PIN      21U

#define AUX_PTT_BUTTON_PORT      PORTB            /* PTB0 (Arduino D4) */
#define AUX_PTT_BUTTON_GPIO      GPIOB
#define AUX_PTT_BUTTON_PIN       0U

/* Speaker & Audio Amplifier Pins */
#define SPK_AUDIO_PORT           PORTB            /* PTB1 (Arduino D3) */
#define SPK_AUDIO_GPIO           GPIOB
#define SPK_AUDIO_PIN            1U

#define SPK_AMP_MUTE_PORT        PORTB            /* PTB2 (Arduino D5) */
#define SPK_AMP_MUTE_GPIO        GPIOB
#define SPK_AMP_MUTE_PIN         2U

/*******************************************************************************
 * Audio & Voice Activity Detection (VAD) Configuration
 ******************************************************************************/
#define AUDIO_CHUNK_SAMPLES          60U              /* 60 samples = 120 bytes (16-bit PCM) */
#define AUDIO_CHUNK_BYTES            (AUDIO_CHUNK_SAMPLES * sizeof(int16_t))

/* Voice Activity Detection (VAD) & Low Power Hands-Free Tuning */
#define VAD_THRESHOLD_AMPLITUDE      1400             /* Acoustic amplitude threshold above DC center bias */
#define VAD_TRIGGER_CONSECUTIVE_CNT  2U               /* Consecutive samples above threshold to confirm voice */
#define VAD_SILENCE_TIMEOUT_CHUNKS   320U             /* ~1.2s silence threshold before auto-stop */
#define VAD_MIN_SPEECH_CHUNKS        35U              /* ~130ms minimum speech length before silence allowed */

/* Protocol Framing Opcodes */
#define OPCODE_START                 0x01U            /* Voice triggered / Audio capture start */
#define OPCODE_DATA                  0x02U            /* Audio/PCM data chunk */
#define OPCODE_END                   0x03U            /* Silence detected / Audio capture end */
#define OPCODE_NOTIF_ALERT           0x10U            /* Incoming WhatsApp notification */
#define OPCODE_READOUT_REPLY         0x20U            /* Reply text readout stream */

/*******************************************************************************
 * Global State
 ******************************************************************************/
static volatile bool s_voice_active = false;
static volatile bool s_aux_jack_inserted = false;
static uint16_t s_vad_trigger_counter = 0U;
static uint32_t s_silence_chunks = 0U;
static uint32_t s_total_speech_chunks = 0U;

/* Audio buffer & BLE transmission packet */
static int16_t s_audio_buf[AUDIO_CHUNK_SAMPLES];
static uint8_t s_ble_tx_packet[AUDIO_CHUNK_BYTES + 1]; /* [Opcode, PCM bytes...] */

/*******************************************************************************
 * Speaker Acoustic Melody Synthesizer
 ******************************************************************************/
void Speaker_Init(void)
{
    CLOCK_EnableClock(kCLOCK_PortB);

    /* Configure PTB1 (Audio Out) as GPIO */
    PORT_SetPinMux(SPK_AUDIO_PORT, SPK_AUDIO_PIN, kPORT_MuxAsGpio);
    gpio_pin_config_t audio_out_config = {
        kGPIO_DigitalOutput,
        0
    };
    GPIO_PinInit(SPK_AUDIO_GPIO, SPK_AUDIO_PIN, &audio_out_config);

    /* Configure PTB2 (Amp Mute) as GPIO */
    PORT_SetPinMux(SPK_AMP_MUTE_PORT, SPK_AMP_MUTE_PIN, kPORT_MuxAsGpio);
    gpio_pin_config_t mute_config = {
        kGPIO_DigitalOutput,
        0 /* Default 0 = Muted */
    };
    GPIO_PinInit(SPK_AMP_MUTE_GPIO, SPK_AMP_MUTE_PIN, &mute_config);
}

void Speaker_Tone(uint32_t frequency_hz, uint32_t duration_ms)
{
    if (frequency_hz == 0U || duration_ms == 0U)
    {
        GPIO_PortClear(SPK_AUDIO_GPIO, 1U << SPK_AUDIO_PIN);
        GPIO_PortClear(SPK_AMP_MUTE_GPIO, 1U << SPK_AMP_MUTE_PIN);
        return;
    }

    uint32_t half_period_us = 1000000U / (2U * frequency_hz);
    uint32_t cycles = (frequency_hz * duration_ms) / 1000U;
    uint32_t coreClk = CLOCK_GetFreq(kCLOCK_CoreSysClk);

    /* Unmute amplifier */
    GPIO_PortSet(SPK_AMP_MUTE_GPIO, 1U << SPK_AMP_MUTE_PIN);

    for (uint32_t i = 0; i < cycles; i++)
    {
        GPIO_PortSet(SPK_AUDIO_GPIO, 1U << SPK_AUDIO_PIN);
        SDK_DelayAtLeastUs(half_period_us, coreClk);
        GPIO_PortClear(SPK_AUDIO_GPIO, 1U << SPK_AUDIO_PIN);
        SDK_DelayAtLeastUs(half_period_us, coreClk);
    }

    /* Mute amplifier */
    GPIO_PortClear(SPK_AMP_MUTE_GPIO, 1U << SPK_AMP_MUTE_PIN);
}

#define RX_AUDIO_BUF_SIZE 32000U
static union {
    uint8_t rx_pcm8k[RX_AUDIO_BUF_SIZE];
    int16_t kws_pcm16k[KWS_INPUT_SAMPLES];
} s_audio_union;
#define s_rx_audio_buf (s_audio_union.rx_pcm8k)
static volatile uint32_t s_rx_audio_len = 0U;
static volatile bool s_rx_audio_ready = false;

static void Speaker_PlayPcm8k(const uint8_t *samples, uint32_t len)
{
    if (samples == NULL || len == 0U)
    {
        return;
    }

    /* 1. Find peak deviation around 128 so quiet TTS clips normalize to full volume */
    int32_t max_dev = 1;
    for (uint32_t i = 0U; i < len; i++)
    {
        int32_t d = (int32_t)samples[i] - 128;
        if (d < 0) d = -d;
        if (d > max_dev) max_dev = d;
    }
    int32_t gain_q8 = (max_dev >= 4) ? ((120 * 256) / max_dev) : 256;
    if (gain_q8 > (12 * 256)) gain_q8 = 12 * 256;

    /* 2. Configure PTB1 as TPM1_CH1 (ALT5) Hardware PWM using FRO6M (46.875 kHz carrier) */
    CLOCK_SetIpSrc(kCLOCK_Tpm1, kCLOCK_IpSrcFro6M);
    CLOCK_SetIpSrcDiv(kCLOCK_Tpm1, kSCG_SysClkDivBy1);

    tpm_config_t tpmConfig;
    TPM_GetDefaultConfig(&tpmConfig);
    tpmConfig.prescale = kTPM_Prescale_Divide_1;
    TPM_Init(TPM1, &tpmConfig);

    uint32_t tpmClk = CLOCK_GetIpFreq(kCLOCK_Tpm1);
    if (tpmClk == 0U)
    {
        tpmClk = 6000000U;
    }

    tpm_chnl_pwm_signal_param_t pwmParam = {0};
    pwmParam.chnlNumber       = kTPM_Chnl_1;
    pwmParam.level            = kTPM_HighTrue;
    pwmParam.dutyCyclePercent = 50U;

    status_t pwmStatus = TPM_SetupPwm(TPM1, &pwmParam, 1U, kTPM_EdgeAlignedPwm, 46875U, tpmClk);
    uint32_t modVal = TPM1->MOD;

    char dbg[96];
    snprintf(dbg, sizeof(dbg), "[SPK] Playing BLE voice (%lu B, peak=%ld, tpm=%lu Hz, st=%ld, mod=%lu)\r\n",
             (unsigned long)len, (long)max_dev, (unsigned long)tpmClk, (long)pwmStatus, (unsigned long)modVal);
    BleApp_SerialPrint(dbg);

    PORT_SetPinMux(SPK_AUDIO_PORT, SPK_AUDIO_PIN, kPORT_MuxAlt5);
    TPM_StartTimer(TPM1, kTPM_SystemClock);

    uint32_t coreClk = CLOCK_GetFreq(kCLOCK_CoreSysClk);

    /* Unmute amplifier */
    GPIO_PortSet(SPK_AMP_MUTE_GPIO, 1U << SPK_AMP_MUTE_PIN);

    for (uint32_t i = 0U; i < len; i++)
    {
        int32_t centered = ((int32_t)samples[i] - 128) * gain_q8;
        int32_t s = 128 + (centered >> 8);
        if (s < 0) s = 0;
        if (s > 255) s = 255;

        TPM1->CONTROLS[1].CnV = ((uint32_t)s * modVal) >> 8;
        SDK_DelayAtLeastUs(125U, coreClk);
        if ((i & 0xFFU) == 0U)
        {
            BluetoothLEHost_HandleMessages();
        }
    }

    /* Stop PWM and restore PTB1 to GPIO for Speaker_Tone chimes */
    TPM_StopTimer(TPM1);
    TPM_Deinit(TPM1);
    PORT_SetPinMux(SPK_AUDIO_PORT, SPK_AUDIO_PIN, kPORT_MuxAsGpio);
    GPIO_PortClear(SPK_AUDIO_GPIO, 1U << SPK_AUDIO_PIN);
    GPIO_PortClear(SPK_AMP_MUTE_GPIO, 1U << SPK_AMP_MUTE_PIN);
}

void Speaker_AudioRxStart(void)
{
    s_rx_audio_ready = false;
    s_rx_audio_len = 0U;
}

void Speaker_AudioRxChunk(const uint8_t *data, uint16_t len)
{
    if (data == NULL || len == 0U || s_rx_audio_ready)
    {
        return;
    }

    uint32_t space = RX_AUDIO_BUF_SIZE - s_rx_audio_len;
    uint32_t to_copy = ((uint32_t)len < space) ? (uint32_t)len : space;
    if (to_copy > 0U)
    {
        FLib_MemCpy(&s_rx_audio_buf[s_rx_audio_len], data, to_copy);
        s_rx_audio_len += to_copy;
    }
}

void Speaker_AudioRxEnd(void)
{
    if (s_rx_audio_len > 0U)
    {
        s_rx_audio_ready = true;
    }
}

void Speaker_PrintBleText(const uint8_t *data, uint16_t len)
{
    if (data == NULL || len == 0U)
    {
        return;
    }
    char buf[200];
    uint16_t copy_len = (len < (uint16_t)(sizeof(buf) - 1U)) ? len : (uint16_t)(sizeof(buf) - 1U);
    FLib_MemCpy(buf, data, copy_len);
    buf[copy_len] = '\0';
    BleApp_SerialPrint("\r\n[WHATSAPP] ");
    BleApp_SerialPrint(buf);
    BleApp_SerialPrint("\r\n");
}

void Speaker_PlayChime(uint8_t chime_type)
{
    uint32_t coreClk = CLOCK_GetFreq(kCLOCK_CoreSysClk);

    switch (chime_type)
    {
        case 1: /* Incoming WhatsApp Notification Chime (High double chime) */
            Speaker_Tone(880U, 120U);  /* A5 */
            SDK_DelayAtLeastUs(40000U, coreClk);
            Speaker_Tone(1320U, 180U); /* E6 */
            break;

        case 2: /* PTT Record Start Chime */
            Speaker_Tone(660U, 90U);
            SDK_DelayAtLeastUs(20000U, coreClk);
            Speaker_Tone(880U, 120U);
            break;

        case 3: /* Success / Readout Sent Chime (Melody: C5 -> E5 -> G5 -> C6) */
            Speaker_Tone(523U, 80U);  /* C5 */
            Speaker_Tone(659U, 80U);  /* E5 */
            Speaker_Tone(784U, 80U);  /* G5 */
            Speaker_Tone(1046U, 180U);/* C6 */
            break;

        default:
            break;
    }
}

/*******************************************************************************
 * AUX Connector ADC & Jack Detect Initialization
 ******************************************************************************/
static void Aux_Connector_Init(void)
{
    CLOCK_EnableClock(kCLOCK_PortA);
    CLOCK_EnableClock(kCLOCK_PortB);

    /* 1. Configure ADC0 for 3.5mm AUX Audio sampling (PTA16 / Arduino A0) */
    PORT_SetPinMux(AUX_ADC_PORT, AUX_ADC_PIN, kPORT_PinDisabledOrAnalog);

    lpadc_config_t lpadcConfig;
    LPADC_GetDefaultConfig(&lpadcConfig);
    lpadcConfig.enableInDozeMode = true;
    lpadcConfig.conversionAverageMode = kLPADC_ConversionAverage1;
    LPADC_Init(AUX_ADC_BASE, &lpadcConfig);

    lpadc_conv_command_config_t cmdConfig;
    LPADC_GetDefaultConvCommandConfig(&cmdConfig);
    cmdConfig.channelNumber = AUX_ADC_USER_CHANNEL;
    cmdConfig.sampleChannelMode = kLPADC_SampleChannelSingleEndSideA;
    LPADC_SetConvCommandConfig(AUX_ADC_BASE, 1U, &cmdConfig);

    lpadc_conv_trigger_config_t triggerConfig;
    LPADC_GetDefaultConvTriggerConfig(&triggerConfig);
    triggerConfig.targetCommandId = 1U;
    triggerConfig.enableHardwareTrigger = false;
    LPADC_SetConvTriggerConfig(AUX_ADC_BASE, 0U, &triggerConfig);

    /* 2. Configure AUX 3.5mm Jack Insertion Detect Pin (PTA21 / Arduino D2) with Pull-Up */
    const port_pin_config_t pullup_config = {
        (uint16_t)kPORT_PullUp,
        (uint16_t)kPORT_HighPullResistor,
        (uint16_t)kPORT_FastSlewRate,
        (uint16_t)kPORT_PassiveFilterDisable,
        (uint16_t)kPORT_OpenDrainDisable,
        (uint16_t)kPORT_LowDriveStrength,
        (uint16_t)kPORT_NormalDriveStrength,
        (uint16_t)kPORT_MuxAsGpio,
        (uint16_t)kPORT_UnlockRegister
    };
    PORT_SetPinConfig(AUX_JACK_DETECT_PORT, AUX_JACK_DETECT_PIN, &pullup_config);
    gpio_pin_config_t jack_input = { kGPIO_DigitalInput, 0 };
    GPIO_PinInit(AUX_JACK_DETECT_GPIO, AUX_JACK_DETECT_PIN, &jack_input);

    /* 3. Configure AUX Push-to-Talk Button (PTB0 / Arduino D4) with Pull-Up */
    PORT_SetPinConfig(AUX_PTT_BUTTON_PORT, AUX_PTT_BUTTON_PIN, &pullup_config);
    gpio_pin_config_t ptt_input = { kGPIO_DigitalInput, 0 };
    GPIO_PinInit(AUX_PTT_BUTTON_GPIO, AUX_PTT_BUTTON_PIN, &ptt_input);
}

static int32_t s_adc_baseline = 32768;

static int16_t Aux_SampleAudio(void)
{
    LPADC_DoSoftwareTrigger(AUX_ADC_BASE, 1U);
    lpadc_conv_result_t result;
    while (!LPADC_GetConvResult(AUX_ADC_BASE, &result, 0U))
    {
    }
    /* Dynamic DC bias baseline tracker (prevents false VAD triggers from resistor tolerance) */
    s_adc_baseline += (((int32_t)result.convValue - s_adc_baseline) >> 7);
    return (int16_t)((int32_t)result.convValue - s_adc_baseline);
}

/*******************************************************************************
 * VoxAssist Audio Sampling, Jack Detection & PTT Handling
 ******************************************************************************/
static const char *KWS_ClassToWord(int kws_class)
{
    switch (kws_class)
    {
        case KWS_CLASS_PARITY:       return "parity";
        case KWS_CLASS_HELLO_PARITY: return "hello parity";
        case KWS_CLASS_HEY_PARITY:   return "hey parity";
        default:                     return NULL;
    }
}

static void VoxAssist_Init(void)
{
    Speaker_Init();
    Aux_Connector_Init();

    /* Play startup chime; live KWS waits for BLE connection in VoxAssist_Process() */
    Speaker_PlayChime(3);
}

static bool VoxAssist_IsBusy(void)
{
    return s_voice_active || s_rx_audio_ready || !BleApp_IsTxQueueEmpty();
}

static void VoxAssist_Process(void)
{
    /* 0. Play incoming BLE voice audio if a full utterance has arrived */
    if (s_rx_audio_ready)
    {
        uint32_t len = s_rx_audio_len;
        s_rx_audio_ready = false;
        Speaker_PlayPcm8k(s_rx_audio_buf, len);
        s_rx_audio_len = 0U;
    }

    /* 1. Check 3.5mm AUX Jack Insertion State (Active Low when inserted) */
    uint32_t jackPin = GPIO_PinRead(AUX_JACK_DETECT_GPIO, AUX_JACK_DETECT_PIN);
    bool jackInserted = (jackPin == 0U);
    if (jackInserted != s_aux_jack_inserted)
    {
        s_aux_jack_inserted = jackInserted;
        BleApp_SerialPrint(jackInserted ? "[AUX] Earphone/Jack inserted\r\n" : "[AUX] Earphone/Jack removed\r\n");
        Speaker_PlayChime(jackInserted ? 2U : 1U);
    }

    /* Require active BLE connection before running KWS or voice capture */
    static bool s_was_ble_connected = false;
    bool isConnected = BleApp_IsConnected();
    if (s_was_ble_connected && !isConnected)
    {
        BleApp_SerialPrint("[SPK] Device disconnected\r\n");
        Speaker_PlayPcm8k(g_disconnected_pcm8k, (uint32_t)sizeof(g_disconnected_pcm8k));
    }
    s_was_ble_connected = isConnected;

    if (!isConnected)
    {
        s_voice_active = false;
        s_vad_trigger_counter = 0U;
        return;
    }

    /* 2. Optional physical button fallback (Active Low on PTB0) */
    uint32_t pttPin = GPIO_PinRead(AUX_PTT_BUTTON_GPIO, AUX_PTT_BUTTON_PIN);
    bool buttonTrigger = (pttPin == 0U);

    /* 3. Hands-Free Voice Activity Detection (VAD) + Live KWS Trigger */
    if (!s_voice_active)
    {
        /* Sample microphone to evaluate ambient acoustic energy */
        int16_t sample = Aux_SampleAudio();
        int32_t amp = (sample < 0) ? -(int32_t)sample : (int32_t)sample;

        if (amp > VAD_THRESHOLD_AMPLITUDE)
        {
            s_vad_trigger_counter++;
        }
        else
        {
            if (s_vad_trigger_counter > 0U)
            {
                s_vad_trigger_counter--;
            }
        }

        /* Speech activity or manual button press: Capture 1s window & run KWS */
        if (s_vad_trigger_counter >= VAD_TRIGGER_CONSECUTIVE_CNT || buttonTrigger)
        {
            s_vad_trigger_counter = 0U;
            uint32_t coreClk = CLOCK_GetFreq(kCLOCK_CoreSysClk);

            for (uint32_t i = 0U; i < KWS_INPUT_SAMPLES; i++)
            {
                s_audio_union.kws_pcm16k[i] = Aux_SampleAudio();
                SDK_DelayAtLeastUs(55U, coreClk);
                if ((i & 0xFFU) == 0U)
                {
                    BluetoothLEHost_HandleMessages();
                }
            }

            float kws_conf = 0.0f;
            int kws_class = KWS_ClassifyAudio(s_audio_union.kws_pcm16k, &kws_conf);
            const char *detected_word = KWS_ClassToWord(kws_class);

            if (detected_word != NULL && kws_conf >= 0.50f)
            {
                BleApp_SerialPrint("\r\n[KWS] Detected keyword: \"");
                BleApp_SerialPrint(detected_word);
                BleApp_SerialPrint("\"\r\n");

                s_voice_active = true;
                s_silence_chunks = 0U;
                s_total_speech_chunks = 0U;

                Speaker_PlayChime(2U); /* Audible chime: Listening started */
                uint8_t op = OPCODE_START;
                BleApp_NotifyPacket(&op, 1U);
            }
        }
    }
    else
    {
        /* 4. Active Listening: Stream 16 kHz audio chunks over BLE & detect end of speech */
        if (BleApp_IsConnected())
        {
            uint32_t coreClk = CLOCK_GetFreq(kCLOCK_CoreSysClk);
            int32_t chunk_max_amp = 0;

            for (uint16_t i = 0; i < AUDIO_CHUNK_SAMPLES; i++)
            {
                s_audio_buf[i] = Aux_SampleAudio();
                int32_t a = (s_audio_buf[i] < 0) ? -(int32_t)s_audio_buf[i] : (int32_t)s_audio_buf[i];
                if (a > chunk_max_amp)
                {
                    chunk_max_amp = a;
                }
                /* ~16 kHz sampling delay (62.5 us per sample) */
                SDK_DelayAtLeastUs(55U, coreClk);
            }

            s_total_speech_chunks++;

            /* Stream the audio chunk */
            s_ble_tx_packet[0] = OPCODE_DATA;
            FLib_MemCpy(&s_ble_tx_packet[1], (uint8_t *)s_audio_buf, AUDIO_CHUNK_BYTES);
            BleApp_NotifyPacket(s_ble_tx_packet, (uint16_t)(AUDIO_CHUNK_BYTES + 1U));

            /* Track voice vs silence within the chunk */
            if (chunk_max_amp > VAD_THRESHOLD_AMPLITUDE || buttonTrigger)
            {
                s_silence_chunks = 0U; /* Active speech in progress */
            }
            else
            {
                s_silence_chunks++;
            }

            /* Silence Timeout: Conclude speech automatically and return to sleep */
            if (s_total_speech_chunks >= VAD_MIN_SPEECH_CHUNKS &&
                s_silence_chunks >= VAD_SILENCE_TIMEOUT_CHUNKS)
            {
                s_voice_active = false;
                uint8_t op = OPCODE_END;
                BleApp_NotifyPacket(&op, 1U);
                Speaker_PlayChime(3U); /* Confirmation chime: Utterance sent */
            }
        }
        else
        {
            /* If BLE is disconnected, reset state back to idle */
            s_voice_active = false;
        }
    }
}

/*******************************************************************************
 * Main Entry Point
 ******************************************************************************/
int main(void)
{
    /* Init OSA: should be called before any other OSA API */
    OSA_Init();

    BOARD_InitHardware();

    /* Start Application services (timers, serial manager, low power, led, button, etc..) */
    APP_InitServices();

    /* Start BLE Platform related ressources such as clocks, Link layer and HCI transport to Link Layer */
    (void)APP_InitBle();

    /* Example of baremetal loop if user doesn't want to use OSA API */
#if (FSL_OSA_BM_TIMER_CONFIG != FSL_OSA_BM_TIMER_NONE)
    OSA_TimeInit();
#endif

    /* Start Host stack */
    BluetoothLEHost_AppInit();

    /* Initialize VoxAssist Hardware (Speaker, AUX Jack, ADC, PTT) */
    VoxAssist_Init();

    while(TRUE)
    {
        OSA_ProcessTasks();
        BluetoothLEHost_HandleMessages();

        /* Connectivity background tasks (usually done in Idle thread) */
        BluetoothLEHost_ProcessIdleTask();

        /* Process VoxAssist audio sampling, jack insertion, and VAD */
        VoxAssist_Process();

        /* Drain stored audio packets from board buffer to mobile over BLE without loss */
        BleApp_ProcessTxQueue();

        OSA_DisableIRQGlobal();

        /* Check if some connectivity tasks have turned to ready state from interrupts */
        if (( OSA_TaskShouldYield() == FALSE ) && ( BluetoothLEHost_IsMessagePending() == FALSE ) && (BluetoothLEHost_IsConnectivityTaskToProcess() == FALSE))
        {
#if defined(gAppLowpowerEnabled_d) && (gAppLowpowerEnabled_d > 0)
            (void)PWR_EnterLowPower(0U);
#else
            if (!VoxAssist_IsBusy())
            {
                __WFI();
            }
#endif
        }

        OSA_EnableIRQGlobal();
    }

    /* Won't run here */
    assert(0);
    return 0;
}
