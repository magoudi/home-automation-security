#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

#include "inc/hw_types.h"
#include "inc/hw_memmap.h"
#include "inc/hw_gpio.h"
#include "inc/hw_i2c.h"

#include "driverlib/sysctl.h"
#include "driverlib/pin_map.h"
#include "driverlib/gpio.h"
#include "driverlib/i2c.h"
#include "driverlib/uart.h"
#include "driverlib/debug.h"
#include "driverlib/adc.h"

#include "utils/uartstdio.h"

// ================= LCD =================

#define I2C_LCD_ADDR 0x27

// ================= Security =================

#define MAX_ATTEMPTS 3
const char CORRECT_PASSCODE[] = "1234";

// ================= NTC 100k Thermistor =================
// Wiring:
// 3.3V -> 100k fixed resistor -> PE2 / AIN1 -> NTC -> GND

#define NTC_ADC_BASE        ADC0_BASE
#define NTC_ADC_SEQUENCE    3
#define NTC_ADC_CHANNEL     ADC_CTL_CH1

#define SERIES_RESISTOR     100000.0f
#define NTC_NOMINAL         100000.0f
#define TEMP_NOMINAL        25.0f
#define BETA_COEFFICIENT    3950.0f
#define TEMP_OFFSET_C       -7.0f
#define ADC_MAX_VALUE       4095.0f

// ================= A4988 Stepper =================
// STEP = PE3
// DIR  = PF1

#define STEP_PORT GPIO_PORTE_BASE
#define STEP_PIN  GPIO_PIN_3

#define DIR_PORT  GPIO_PORTF_BASE
#define DIR_PIN   GPIO_PIN_1

// Full step mode: 200 steps = 1 full rotation
// If using microstepping:
// Half = 400, Quarter = 800, Eighth = 1600, Sixteenth = 3200
#define STEPS_PER_REVOLUTION 200
#define CURTAIN_ROTATIONS    3
#define CURTAIN_TOTAL_STEPS  (STEPS_PER_REVOLUTION * CURTAIN_ROTATIONS)

// ================= Globals =================

bool isLocked = false;
bool motionPreviouslyDetected = false;
bool motionEnabled = true;
int wrongAttempts = 0;
bool alarmActive = false;
bool keypadBlocked = false;

bool motorDirection = true;
uint32_t motorDelayUs = 3000;

uint32_t tempCounter = 0;

typedef enum
{
    CURTAIN_CLOSED = 0,
    CURTAIN_OPEN = 1,
    CURTAIN_MOVING = 2
} CurtainState;

CurtainState curtainState = CURTAIN_CLOSED;

// ================= Prototypes =================

void Device_Ini(void);
void UART_Monitor_Ini(void);
void ESP32_UART_Ini(void);
void ESP32_SendString(const char *str);
void Check_ESP32_Command(void);

char Keypad_Scan(void);

void Trigger_Buzzer(void);
void Unlock_System(void);
void Lock_System(void);
void Reset_Alarm(void);
void Check_Motion(void);

void LCD_Init(void);
void LCD_Cmd(uint8_t cmd);
void LCD_Char(uint8_t data);
void LCD_Print(char *str);
void LCD_WriteNibble(uint8_t nibble, uint8_t rs);
void LCD_I2C_Write(uint8_t data);

void DelayUs(uint32_t us);

void ADC_NTC_Init(void);
uint32_t ADC_ReadRaw(void);
float NTC_ReadTemperatureC(void);
void Send_Temperature_Automatically(void);

void Stepper_Init(void);
void Stepper_SetDir(bool clockwise);
void Stepper_RunOneStep(uint32_t delay_us);
void Stepper_MoveSteps(uint32_t steps, bool clockwise);

void Curtain_Open(void);
void Curtain_Close(void);

// ================= Main =================

int main(void)
{
    char enteredCode[5] = "";
    int digitIndex = 0;

    SysCtlClockSet(SYSCTL_SYSDIV_5 |
                   SYSCTL_USE_PLL |
                   SYSCTL_XTAL_16MHZ |
                   SYSCTL_OSC_MAIN);

    SysCtlDelay(SysCtlClockGet() / 3);

    UART_Monitor_Ini();
    UARTprintf("UART0 debug ready\n");

    Device_Ini();
    UARTprintf("Device init done\n");

    ESP32_UART_Ini();
    UARTprintf("ESP32 UART ready\n");

    Unlock_System();

    UARTprintf("System Online\n");

    LCD_Cmd(0x01);
    LCD_Print("System Ready");

    Stepper_SetDir(motorDirection);

    while(1)
    {
        // Stepper is idle by default.
        // It only moves when receiving O or C command.

        Check_ESP32_Command();

        Check_Motion();

        // Send temperature automatically, but not too often.
        // Sending too often can make ESP32 busy posting temp updates.
        tempCounter++;

        if(tempCounter > 20000)
        {
            tempCounter = 0;
            Send_Temperature_Automatically();
        }

        if(keypadBlocked)
        {
            static uint32_t blockDelay = 0;

            if(blockDelay++ % 50 == 0)
            {
                LCD_Cmd(0x01);
                LCD_Print("KEYPAD BLOCKED");
                LCD_Cmd(0xC0);
                LCD_Print("Send R via App");
            }
        }
        else
        {
            char key = Keypad_Scan();

            if(key != 0)
            {
                while(Keypad_Scan() != 0)
                {
                    Check_ESP32_Command();
                    Check_Motion();
                }

                if(key != '#')
                {
                    if(isLocked)
                    {
                        LCD_Char('*');
                    }

                    UARTprintf("*");

                    if(digitIndex == 0)
                    {
                        Reset_Alarm();
                    }

                    if(digitIndex < 4)
                    {
                        enteredCode[digitIndex++] = key;
                    }

                    if(digitIndex == 4)
                    {
                        enteredCode[4] = '\0';

                        if(strcmp(enteredCode, CORRECT_PASSCODE) == 0)
                        {
                            Unlock_System();
                            wrongAttempts = 0;
                            keypadBlocked = false;
                        }
                        else
                        {
                            wrongAttempts++;

                            LCD_Cmd(0x01);
                            LCD_Print("WRONG CODE");

                            UARTprintf("Wrong attempt %d/%d\n",
                                       wrongAttempts,
                                       MAX_ATTEMPTS);

                            if(wrongAttempts >= MAX_ATTEMPTS)
                            {
                                Trigger_Buzzer();
                                alarmActive = true;
                                keypadBlocked = true;

                                ESP32_SendString("ALARM:WRONG_ATTEMPTS\n");

                                LCD_Cmd(0x01);
                                LCD_Print("KEYPAD BLOCKED");
                            }
                        }

                        digitIndex = 0;
                        enteredCode[0] = '\0';
                    }
                }
            }
        }
    }
}

// ================= Device Init =================

void Device_Ini(void)
{
    SysCtlPeripheralEnable(SYSCTL_PERIPH_GPIOA);
    SysCtlPeripheralEnable(SYSCTL_PERIPH_GPIOB);
    SysCtlPeripheralEnable(SYSCTL_PERIPH_GPIOD);
    SysCtlPeripheralEnable(SYSCTL_PERIPH_GPIOE);
    SysCtlPeripheralEnable(SYSCTL_PERIPH_GPIOF);
    SysCtlPeripheralEnable(SYSCTL_PERIPH_I2C2);

    while(!SysCtlPeripheralReady(SYSCTL_PERIPH_GPIOA));
    while(!SysCtlPeripheralReady(SYSCTL_PERIPH_GPIOB));
    while(!SysCtlPeripheralReady(SYSCTL_PERIPH_GPIOD));
    while(!SysCtlPeripheralReady(SYSCTL_PERIPH_GPIOE));
    while(!SysCtlPeripheralReady(SYSCTL_PERIPH_GPIOF));
    while(!SysCtlPeripheralReady(SYSCTL_PERIPH_I2C2));

    // Unlock PD7 for UART2 TX
    HWREG(GPIO_PORTD_BASE + GPIO_O_LOCK) = GPIO_LOCK_KEY;
    HWREG(GPIO_PORTD_BASE + GPIO_O_CR) |= GPIO_PIN_7;

    // PIR sensor on PD3
    GPIOPinTypeGPIOInput(GPIO_PORTD_BASE, GPIO_PIN_3);
    GPIOPadConfigSet(GPIO_PORTD_BASE,
                     GPIO_PIN_3,
                     GPIO_STRENGTH_2MA,
                     GPIO_PIN_TYPE_STD_WPD);

    // Keypad PB0-PB3 rows output, PB4-PB7 columns input
    HWREG(GPIO_PORTB_BASE + GPIO_O_AFSEL) &= ~(0xFF);

    GPIOPinTypeGPIOOutput(GPIO_PORTB_BASE,
                          GPIO_PIN_0 | GPIO_PIN_1 |
                          GPIO_PIN_2 | GPIO_PIN_3);

    GPIOPinTypeGPIOInput(GPIO_PORTB_BASE,
                         GPIO_PIN_4 | GPIO_PIN_5 |
                         GPIO_PIN_6 | GPIO_PIN_7);

    GPIOPadConfigSet(GPIO_PORTB_BASE,
                     GPIO_PIN_4 | GPIO_PIN_5 |
                     GPIO_PIN_6 | GPIO_PIN_7,
                     GPIO_STRENGTH_2MA,
                     GPIO_PIN_TYPE_STD_WPD);

    // PF1 = A4988 DIR
    // PF2 = buzzer
    // PF3 = green LED
    GPIOPinTypeGPIOOutput(GPIO_PORTF_BASE,
                          GPIO_PIN_1 | GPIO_PIN_2 | GPIO_PIN_3);

    // LCD I2C2: PE4 = SCL, PE5 = SDA
    GPIOPinConfigure(GPIO_PE4_I2C2SCL);
    GPIOPinConfigure(GPIO_PE5_I2C2SDA);

    GPIOPinTypeI2CSCL(GPIO_PORTE_BASE, GPIO_PIN_4);
    GPIOPinTypeI2C(GPIO_PORTE_BASE, GPIO_PIN_5);

    I2CMasterInitExpClk(I2C2_BASE, SysCtlClockGet(), false);

    ADC_NTC_Init();
    Stepper_Init();
    LCD_Init();
}

// ================= UART0 Debug =================

void UART_Monitor_Ini(void)
{
    SysCtlPeripheralEnable(SYSCTL_PERIPH_UART0);
    SysCtlPeripheralEnable(SYSCTL_PERIPH_GPIOA);

    while(!SysCtlPeripheralReady(SYSCTL_PERIPH_UART0));
    while(!SysCtlPeripheralReady(SYSCTL_PERIPH_GPIOA));

    GPIOPinConfigure(GPIO_PA0_U0RX);
    GPIOPinConfigure(GPIO_PA1_U0TX);

    GPIOPinTypeUART(GPIO_PORTA_BASE, GPIO_PIN_0 | GPIO_PIN_1);

    UARTStdioConfig(0, 115200, SysCtlClockGet());
}

// ================= ESP32 UART2 =================

void ESP32_UART_Ini(void)
{
    SysCtlPeripheralEnable(SYSCTL_PERIPH_UART2);
    while(!SysCtlPeripheralReady(SYSCTL_PERIPH_UART2));

    GPIOPinConfigure(GPIO_PD6_U2RX);
    GPIOPinConfigure(GPIO_PD7_U2TX);

    GPIOPinTypeUART(GPIO_PORTD_BASE, GPIO_PIN_6 | GPIO_PIN_7);

    UARTConfigSetExpClk(UART2_BASE,
                        SysCtlClockGet(),
                        9600,
                        UART_CONFIG_WLEN_8 |
                        UART_CONFIG_STOP_ONE |
                        UART_CONFIG_PAR_NONE);
}

void ESP32_SendString(const char *str)
{
    while(*str)
    {
        UARTCharPut(UART2_BASE, *str++);
    }
}

void Check_ESP32_Command(void)
{
    while(UARTCharsAvail(UART2_BASE))
    {
        char cmd = UARTCharGet(UART2_BASE);

        if(cmd == '\r' || cmd == '\n' || cmd == ' ')
        {
            continue;
        }

        UARTprintf("ESP32 command: %c\n", cmd);

        if(cmd == 'L' || cmd == 'l')
        {
            Lock_System();
        }
        else if(cmd == 'B' || cmd == 'b')
        {
            Reset_Alarm();
            ESP32_SendString("STATUS:BUZZER_OFF\n");
        }
        else if(cmd == 'R' || cmd == 'r')
        {
            keypadBlocked = false;
            wrongAttempts = 0;
            Reset_Alarm();

            LCD_Cmd(0x01);
            LCD_Print("KEYPAD RESET");

            ESP32_SendString("STATUS:KEYPAD_RESET\n");

            UARTprintf("Keypad reset\n");
        }
        else if(cmd == 'M' || cmd == 'm')
        {
            if(isLocked)
            {
                motionEnabled = false;
                ESP32_SendString("STATUS:MOTION_DISABLED\n");
                UARTprintf("Motion disabled\n");
            }
        }
        else if(cmd == 'T' || cmd == 't')
        {
            Send_Temperature_Automatically();
        }
        else if(cmd == 'O' || cmd == 'o')
        {
            Curtain_Open();
        }
        else if(cmd == 'C' || cmd == 'c')
        {
            Curtain_Close();
        }
    }
}

// ================= Lock / Buzzer =================

void Unlock_System(void)
{
    isLocked = false;
    motionEnabled = true;
    wrongAttempts = 0;
    keypadBlocked = false;

    Reset_Alarm();

    GPIOPinWrite(GPIO_PORTF_BASE, GPIO_PIN_3, GPIO_PIN_3);

    LCD_Cmd(0x01);
    LCD_Print("UNLOCKED");

    ESP32_SendString("STATUS:UNLOCKED\n");

    UARTprintf("System Unlocked\n");
}

void Lock_System(void)
{
    isLocked = true;

    GPIOPinWrite(GPIO_PORTF_BASE, GPIO_PIN_3, 0);

    LCD_Cmd(0x01);
    LCD_Print("LOCKED. PIN:");
    LCD_Cmd(0xC0);

    Reset_Alarm();

    ESP32_SendString("STATUS:LOCKED\n");

    UARTprintf("System Locked\n");
}

void Trigger_Buzzer(void)
{
    GPIOPinWrite(GPIO_PORTF_BASE, GPIO_PIN_2, GPIO_PIN_2);
    GPIOPinWrite(GPIO_PORTF_BASE, GPIO_PIN_3, 0);

    UARTprintf("Buzzer Triggered\n");
}

void Reset_Alarm(void)
{
    GPIOPinWrite(GPIO_PORTF_BASE, GPIO_PIN_2, 0);
    alarmActive = false;

    UARTprintf("Alarm Reset\n");
}

// ================= Motion =================

void Check_Motion(void)
{
    if(!isLocked || !motionEnabled)
    {
        motionPreviouslyDetected = false;
        return;
    }

    bool currentMotion =
        (GPIOPinRead(GPIO_PORTD_BASE, GPIO_PIN_3) & GPIO_PIN_3) != 0;

    if(currentMotion && !motionPreviouslyDetected)
    {
        UARTprintf("Motion detected\n");
        ESP32_SendString("ALERT:MOTION_DETECTED\n");
    }

    motionPreviouslyDetected = currentMotion;
}

// ================= Keypad =================

char Keypad_Scan(void)
{
    char keys[4][4] =
    {
        {'1','2','3','A'},
        {'4','5','6','B'},
        {'7','8','9','C'},
        {'*','0','#','D'}
    };

    int r;

    for(r = 0; r < 4; r++)
    {
        GPIOPinWrite(GPIO_PORTB_BASE,
                     GPIO_PIN_0 | GPIO_PIN_1 |
                     GPIO_PIN_2 | GPIO_PIN_3,
                     (1 << r));

        SysCtlDelay(500);

        uint32_t cols =
            GPIOPinRead(GPIO_PORTB_BASE,
                        GPIO_PIN_4 | GPIO_PIN_5 |
                        GPIO_PIN_6 | GPIO_PIN_7);

        if(cols & GPIO_PIN_4) return keys[r][0];
        if(cols & GPIO_PIN_5) return keys[r][1];
        if(cols & GPIO_PIN_6) return keys[r][2];
        if(cols & GPIO_PIN_7) return keys[r][3];
    }

    return 0;
}

// ================= LCD =================

void LCD_I2C_Write(uint8_t data)
{
    I2CMasterSlaveAddrSet(I2C2_BASE, I2C_LCD_ADDR, false);
    I2CMasterDataPut(I2C2_BASE, data);
    I2CMasterControl(I2C2_BASE, I2C_MASTER_CMD_SINGLE_SEND);

    while(I2CMasterBusy(I2C2_BASE));
}

void LCD_WriteNibble(uint8_t nibble, uint8_t rs)
{
    uint8_t data = (nibble & 0xF0) | rs | 0x08;

    LCD_I2C_Write(data | 0x04);
    SysCtlDelay(80000);

    LCD_I2C_Write(data & ~0x04);
    SysCtlDelay(80000);
}

void LCD_Cmd(uint8_t cmd)
{
    LCD_WriteNibble(cmd & 0xF0, 0);
    LCD_WriteNibble((cmd << 4) & 0xF0, 0);
}

void LCD_Char(uint8_t data)
{
    LCD_WriteNibble(data & 0xF0, 0x01);
    LCD_WriteNibble((data << 4) & 0xF0, 0x01);
}

void LCD_Print(char *str)
{
    while(*str)
    {
        LCD_Char(*str++);
    }
}

void LCD_Init(void)
{
    SysCtlDelay(SysCtlClockGet() / 5);

    LCD_WriteNibble(0x30, 0);
    SysCtlDelay(SysCtlClockGet() / 50);

    LCD_WriteNibble(0x30, 0);
    SysCtlDelay(SysCtlClockGet() / 100);

    LCD_WriteNibble(0x30, 0);
    LCD_WriteNibble(0x20, 0);

    LCD_Cmd(0x28);
    LCD_Cmd(0x0C);
    LCD_Cmd(0x01);

    SysCtlDelay(SysCtlClockGet() / 50);
}

// ================= Delay =================

void DelayUs(uint32_t us)
{
    while(us--)
    {
        SysCtlDelay(SysCtlClockGet() / 3000000);
    }
}

// ================= NTC ADC =================

void ADC_NTC_Init(void)
{
    SysCtlPeripheralEnable(SYSCTL_PERIPH_ADC0);
    while(!SysCtlPeripheralReady(SYSCTL_PERIPH_ADC0));

    // PE2 = AIN1
    GPIOPinTypeADC(GPIO_PORTE_BASE, GPIO_PIN_2);

    ADCSequenceDisable(NTC_ADC_BASE, NTC_ADC_SEQUENCE);

    ADCSequenceConfigure(NTC_ADC_BASE,
                         NTC_ADC_SEQUENCE,
                         ADC_TRIGGER_PROCESSOR,
                         0);

    ADCSequenceStepConfigure(NTC_ADC_BASE,
                             NTC_ADC_SEQUENCE,
                             0,
                             NTC_ADC_CHANNEL | ADC_CTL_IE | ADC_CTL_END);

    ADCSequenceEnable(NTC_ADC_BASE, NTC_ADC_SEQUENCE);

    ADCIntClear(NTC_ADC_BASE, NTC_ADC_SEQUENCE);
}

uint32_t ADC_ReadRaw(void)
{
    uint32_t adcValue;

    ADCIntClear(NTC_ADC_BASE, NTC_ADC_SEQUENCE);

    ADCProcessorTrigger(NTC_ADC_BASE, NTC_ADC_SEQUENCE);

    while(!ADCIntStatus(NTC_ADC_BASE, NTC_ADC_SEQUENCE, false));

    ADCSequenceDataGet(NTC_ADC_BASE, NTC_ADC_SEQUENCE, &adcValue);

    return adcValue;
}

float NTC_ReadTemperatureC(void)
{
    uint32_t adcRaw;
    float voltageRatio;
    float resistance;
    float steinhart;

    adcRaw = ADC_ReadRaw();

    if(adcRaw == 0)
    {
        adcRaw = 1;
    }

    if(adcRaw >= 4095)
    {
        adcRaw = 4094;
    }

    /*
       Wiring:
       3.3V -> 100k fixed resistor -> PE2 ADC -> NTC -> GND

       Formula:
       Rntc = Rfixed * ADC / (4095 - ADC)
    */

    voltageRatio = (float)adcRaw / ADC_MAX_VALUE;

    resistance = SERIES_RESISTOR * voltageRatio / (1.0f - voltageRatio);

    steinhart = resistance / NTC_NOMINAL;
    steinhart = logf(steinhart);
    steinhart /= BETA_COEFFICIENT;
    steinhart += 1.0f / (TEMP_NOMINAL + 273.15f);
    steinhart = 1.0f / steinhart;
    steinhart -= 273.15f;

    return steinhart + TEMP_OFFSET_C;
}

void Send_Temperature_Automatically(void)
{
    float tempC;
    int tempInt;
    char msg[50];

    tempC = NTC_ReadTemperatureC();

    if(tempC >= 0)
    {
        tempInt = (int)(tempC + 0.5f);
    }
    else
    {
        tempInt = (int)(tempC - 0.5f);
    }

    sprintf(msg, "TEMP:%d,HUM:null\n", tempInt);

    ESP32_SendString(msg);

    UARTprintf("Sent to ESP32: %s", msg);

    // Do NOT update LCD here.
}

// ================= Curtain / Stepper =================

void Stepper_Init(void)
{
    GPIOPinTypeGPIOOutput(STEP_PORT, STEP_PIN);
    GPIOPinTypeGPIOOutput(DIR_PORT, DIR_PIN);

    GPIOPinWrite(STEP_PORT, STEP_PIN, 0);
    GPIOPinWrite(DIR_PORT, DIR_PIN, 0);
}

void Stepper_SetDir(bool clockwise)
{
    if(clockwise)
    {
        GPIOPinWrite(DIR_PORT, DIR_PIN, DIR_PIN);
    }
    else
    {
        GPIOPinWrite(DIR_PORT, DIR_PIN, 0);
    }

    DelayUs(5);
}

void Stepper_RunOneStep(uint32_t delay_us)
{
    GPIOPinWrite(STEP_PORT, STEP_PIN, STEP_PIN);
    DelayUs(delay_us);

    GPIOPinWrite(STEP_PORT, STEP_PIN, 0);
    DelayUs(delay_us);
}

void Stepper_MoveSteps(uint32_t steps, bool clockwise)
{
    uint32_t i;

    Stepper_SetDir(clockwise);

    for(i = 0; i < steps; i++)
    {
        Stepper_RunOneStep(motorDelayUs);
    }
}

void Curtain_Open(void)
{
    if(curtainState == CURTAIN_OPEN)
    {
        UARTprintf("Curtains already open\n");
        ESP32_SendString("STATUS:CURTAIN_ALREADY_OPEN\n");
        return;
    }

    if(curtainState == CURTAIN_MOVING)
    {
        UARTprintf("Curtains already moving\n");
        ESP32_SendString("STATUS:CURTAIN_MOVING\n");
        return;
    }

    UARTprintf("Opening curtains...\n");
    ESP32_SendString("STATUS:CURTAIN_OPENING\n");

    LCD_Cmd(0x01);
    LCD_Print("OPENING...");

    curtainState = CURTAIN_MOVING;

    Stepper_MoveSteps(CURTAIN_TOTAL_STEPS, true);

    curtainState = CURTAIN_OPEN;

    UARTprintf("Curtains open\n");
    ESP32_SendString("STATUS:CURTAIN_OPEN\n");

    LCD_Cmd(0x01);
    LCD_Print("CURTAIN OPEN");
}

void Curtain_Close(void)
{
    if(curtainState == CURTAIN_CLOSED)
    {
        UARTprintf("Curtains already closed\n");
        ESP32_SendString("STATUS:CURTAIN_ALREADY_CLOSED\n");
        return;
    }

    if(curtainState == CURTAIN_MOVING)
    {
        UARTprintf("Curtains already moving\n");
        ESP32_SendString("STATUS:CURTAIN_MOVING\n");
        return;
    }

    UARTprintf("Closing curtains...\n");
    ESP32_SendString("STATUS:CURTAIN_CLOSING\n");

    LCD_Cmd(0x01);
    LCD_Print("CLOSING...");

    curtainState = CURTAIN_MOVING;

    Stepper_MoveSteps(CURTAIN_TOTAL_STEPS, false);

    curtainState = CURTAIN_CLOSED;

    UARTprintf("Curtains closed\n");
    ESP32_SendString("STATUS:CURTAIN_CLOSED\n");

    LCD_Cmd(0x01);
    LCD_Print("CURTAIN CLOSED");
}