/*----------------------------------------------------------------\
@ Embedded Controller by Young-Keun Kim - Handong Global University
Author           : YeeunJi
Student ID       : 22400714
Description      : MCU1 claw machine
                    coin, keypad (1-6) and joystick input, losing-slot selection,
                    Z axis and gripper control (FSR, limit switches), 
                    USART1 link to MCU2
/----------------------------------------------------------------*/

// Final version for submission
#include "ecSTM32F4v2.h"
#include "stdlib.h"
#include "string.h"
#include "stdio.h"

// ----- pins -----
#define Z_PWM   PA_6    // Z-axis driver IA
#define Z_DIR   PC_0    // Z-axis driver IB
#define CLAW_A  PA_1    // Claw driver A-IA
#define CLAW_B  PA_7    // Claw driver A-IB
#define FSR     PA_0    // FSR
#define IR_COIN PB_0    // Coin detection
#define JOY_X   PC_1    // Joystick VRx
#define JOY_Y   PB_1    // Joystick VRy
#define BTN     PB_8    // Grab button, EXTI8
//#define SHOCK   PB_9    // Shock sensor not used.
#define LIMIT_PIN PA_4        // Claw limit switch (MCU1 A2)

#define Z_LIMIT   PB_9    // Z-axis limit switch




// Keypad setup
PinName_t rowPin[4] = {PB_3, PB_5, PB_4, PB_6};   // D3, D4, D5, D10
PinName_t colPin[3] = {PB_10, PA_8, PC_7};         // D6, D7, D9
// Key characters by row and column, matched to the actual keypad wiring order
const char keymap[4][3] = {
    {'7','8','9'},
    {'1','2','3'},
    {'4','5','6'},
    {'*','0','#'}
};

// ----- Tuning values (unit: ms) -----
// Up-direction PWM duty. With this driver, a smaller value turns the motor harder (0.2 = 80%)
#define UP_DUTY             0.2f    // Up power: 0 = 100%, 0.2 = 80%
#define UP_KICK             100     // Run at 100% for the first 100 ms when going up
#define Z_DOWN_TIME         5000    // 5 s to reach the floor (measured 4.42 s + margin), faster due to gravity
#define Z_UP_TIME           6000    // 6 s to the top (not used now: replaced by Z limit + Z_UP_MAX)
#define CLAW_CLOSE_MAX      15000   // Max close time 15 s (14.3 s + margin)
#define CLAW_OPEN_TIME      7000    // Open for 7 s (fully open takes 11.3 s)
#define CLAW_HOME_OPEN_TIME 8000    // Homing: open time after the limit closes (8 s)
#define CLAW_HOME_MAX       15000   // Homing: max close time (safety)
#define Z_BACK_TIME         100    // When the Z limit is hit, move down for 0.1 s (100 ms)
#define Z_UP_MAX            10000   // Stop after 10 s even if the Z limit is not pressed (safety against switch failure)
// FSR threshold 100. A grab is detected when values stay at or above this
#define fsr_threshold       100        // At or above this for FSR_CNT (8 ticks) in a row counts as a grab; goes up 3 s later.
#define FSR_IGNORE          500     // Ignore FSR for 0.5 s after the claw starts closing (motor start noise)
#define FSR_CNT             8      // Must exceed the threshold for 8 ticks (80 ms) in a row (ignores single spikes)

// If the limit is hit while grabbing, do not go up right away; keep watching the FSR.
// Extra time to keep closing while waiting for the FSR after the claw limit is pressed
#define CLAW_EXTRA_TIME  2000  // Extra close time (ms), set after measurement
// ----- Joystick -----
#define JOY_LOW    1000
#define JOY_HIGH   3000
#define JOY_TIME   40000   // Joystick time limit 40 s (lowers automatically after that)




// 12 MCU1 FSM states: idle, wait for XY, lower, grab, raise, wait for exit, release, wait for result, joystick, home close, home open, Z back
typedef enum { IDLE, WAIT_XY, Z_DOWN, GRAB, Z_UP, WAIT_EXIT, RELEASE, WAIT_RESULT, JOY_MOVE, CLAW_HOME_CLOSE, CLAW_HOME_OPEN, Z_BACK } State;   // State declaration
State state = IDLE; // Start in IDLE

// FSR state
// Three channels read in order by the injected ADC: FSR, joystick X, joystick Y
PinName_t seqCHn[3] = {PA_0, JOY_X, JOY_Y};    // FSR on A0 (PA0), joystick X and Y read through ADC
volatile uint32_t fsr = 0;
volatile uint32_t joy_x = 2048, joy_y = 2048;  // Joystick values (about 2048 at center)



// Interrupt flags
// Set to 1 by TIM4 every 10 ms, so the main loop runs on a 10 ms period
volatile uint32_t tick_flag = 0;
volatile uint32_t coin_flag = 0;
volatile uint32_t btn_flag = 0;                // Button interrupt flag
volatile uint32_t key_time = 0;

// Queue of characters received from MCU2 (so back-to-back 'F', 'D' are not lost)
// 16-slot circular queue for characters from MCU2 (or Tera Term)
volatile char answer_q[16];
volatile uint8_t q_head = 0, q_tail = 0;

uint32_t last_clock = 0;                       // Coin debounce
uint32_t last_btn = 0;                         // Button debounce
uint32_t last_shock = 0;                       // Shock debounce (shock sensor not used, unused now)
uint32_t fsr_print = 0;                        // FSR print timer
uint32_t limit_print = 0;                      // Limit print timer
uint32_t last_time = 0;                        // Start time of each step (msTicks)

uint32_t remain_coin = 0;
// Losing slot numbers for this round. Only the first three entries are used
uint32_t fail[4] = {1, 2, 3, 4};
uint32_t fail_ready = 0;
// Marks that the random seed has been set once
uint32_t randy = 0;

// Selected key as an integer
uint32_t pick = 0;
uint32_t catch_flag = 0;
uint32_t btn_pressed = 0;                      // Button press that passed debounce
uint32_t up_kicked = 0;                        // Whether the first 100 ms (UP_KICK) of going up has passed
// Number of consecutive ticks the claw limit is pressed
uint8_t  limit_cnt = 0;                        // Claw limit consecutive press check
uint8_t  z_limit_cnt = 0;                      // Z limit consecutive press check
uint8_t  fsr_cnt = 0;                          // Consecutive ticks the FSR is above the threshold (like the limit switch)
// Key from this scan and from the previous scan, kept to catch only the moment a key is pressed
char key = 0, prev_key = 0;
// Previous joystick direction, kept so a new direction is sent to MCU2 only when it changes
char joy_prev = 'S';                           // Previous direction (send only on change)
char msg[20]; // Message buffer for keypad data sent to the other MCU


// Added because during debugging the claw limit closed first and the flag was not set
// Marks that the claw limit was pressed for the first time
volatile uint32_t limit_hit_flag = 0;
volatile uint32_t limit_hit_time = 0;

// Function declarations
void setup(void);
void game_start(void);
void send_key(const char *msg);
void make_fail(void);
int  is_fail(uint32_t num);
char joy_dir(void);                            // Read joystick direction

// ----- Z axis -----
// Z motor stop (brake)
void z_brake(void){
    GPIO_write(Z_DIR, HIGH);
    // IA is also set to duty 1.0 (HIGH), so both inputs are HIGH and the motor stops
    PWM_duty(Z_PWM, 1.0f);
}
void z_run_down(void){
    GPIO_write(Z_DIR, LOW);
    PWM_duty(Z_PWM, 1.0f);
}
void z_run_up(float duty){
    GPIO_write(Z_DIR, HIGH);
    // IB is HIGH, so a smaller duty gives more real power
    PWM_duty(Z_PWM, duty);
}

// ----- Claw -----
void claw_close(void){
    GPIO_write(CLAW_A, HIGH);
    GPIO_write(CLAW_B, LOW);
}

void claw_open(void){
    GPIO_write(CLAW_A, LOW);
    GPIO_write(CLAW_B, HIGH);
}
void claw_stop(void){
    GPIO_write(CLAW_A, LOW);
    GPIO_write(CLAW_B, LOW);
}

void setup(void){
    RCC_PLL_init();
    SysTick_init();
    USART2_init();

    USART1_init();
    // USART1 baud rate 9600 bps
    USART1_baud(9600);
    USART1->CR1 |= USART_CR1_RXNEIE;
    NVIC_EnableIRQ(USART1_IRQn);

    // USART1 RX pin pull-up, so no stray characters arrive while MCU2 is off
    GPIO_pupd(PA_10, 1);       // USART1 RX pull-up: blocks garbage characters even if MCU2 TX is not on yet

    // Z motor initialization
    GPIO_init(Z_DIR, OUTPUT);
    PWM_init(Z_PWM, 1);

    // Claw motor initialization
    GPIO_init(CLAW_A, OUTPUT);
    GPIO_init(CLAW_B, OUTPUT);

    // For the claw
    GPIO_init(LIMIT_PIN, INPUT);
    // Claw limit pin pull-down, reads HIGH when pressed
    GPIO_pupd(LIMIT_PIN, 2);

    // For the Z axis
    GPIO_init(Z_LIMIT, INPUT);
    GPIO_pupd(Z_LIMIT, 2);    // Pull-down

    // FSR initialization
    JADC_init(PA_0);
    JADC_init(JOY_X);
    JADC_init(JOY_Y);
    // Injected ADC order set to three channels: FSR, X, Y
    JADC_sequence(seqCHn, 3);  // (FSR, X, Y)
    // TIM5 starts an ADC conversion every 50 ms (rising-edge trigger)
    JADC_trigger_init(TIM5, 50, ADC_RISE);

    // Keypad initialization
    for(int r = 0; r < 4; r++){
        GPIO_init(rowPin[r], OUTPUT);
        GPIO_write(rowPin[r], HIGH);       // All rows HIGH by default
    }
    for(int c = 0; c < 3; c++){
        GPIO_init(colPin[c], INPUT);
        // Column pin pull-up. Reads 0 when a pressed key connects it to the LOW row
        GPIO_pupd(colPin[c], 1);           // Pull-up
    }

    // TIM4 update interrupt every 10 ms, the base period of the main loop
    TIM_UI_init(TIM4, 10);     // Interrupt every 10 ms

    // IR COIN
    GPIO_init(IR_COIN, INPUT);
    GPIO_pupd(IR_COIN, 1);
    // Coin IR falling-edge interrupt (EXTI0), priority 0
    EXTI_init(IR_COIN, FALL, 0);   // A coin enters on the falling edge
    // Grab button
    GPIO_init(BTN, INPUT);
    GPIO_pupd(BTN, 1);
    EXTI_init(BTN, FALL, 0);
    // Triggers the moment it is pressed (reads 0 when pressed)


    // Initial setting
    z_brake();
    claw_stop();

}

int main(void){
    setup();
    printf("game start\r\n");

    while(1){
        // If the 10 ms tick has not arrived yet, check again
        if(!tick_flag)
        continue;
        // Clear the tick flag and start this 10 ms step
        tick_flag = 0;

        //printf("fsr is %lu\r\n", fsr);
        // Check the limit switch (confirmed when pressed for 20 ms in a row)
        if(GPIO_read(LIMIT_PIN)) {
            if(limit_cnt < 5)
            limit_cnt++;
        }
        else{
            // Reset to 0 when released. Counted as pressed only at 2 or more (removes chattering)
            limit_cnt = 0;
        }

        // Check the Z limit (same method as the claw limit, confirmed after 20 ms in a row)
        if(GPIO_read(Z_LIMIT)) {
            if(z_limit_cnt < 5)
            z_limit_cnt++;
        }
        else{
            z_limit_cnt = 0;
        }

        // Like the limit switch, the FSR counts only when it stays above the threshold (a single noise spike resets it to 0)
        if(fsr >= fsr_threshold) {
            if(fsr_cnt < 50)
            fsr_cnt++;
        }
        else{
            fsr_cnt = 0;
        }

        // Take one character received from MCU2 (or my Tera Term)
        // Received character for this tick, 0 if none
        char m = 0;
        if(q_tail != q_head){
            m = answer_q[q_tail];
            q_tail = (q_tail + 1) % 16;
            printf("[RX] %c\r\n", m);   // Echo the received character
        }

        if(coin_flag){
            coin_flag = 0;
            // Ignore repeated signals within 300 ms (debounce)
            if(timer_check(&last_clock, 300)){
                if(!randy){
                    // Seed the random generator with the time of the first coin, so each run gives different losing slots
                    srand(msTicks);
                    randy = 1;
                }
                remain_coin++;
                // Coin inserted
                sprintf(msg, "C%lu", remain_coin);
                send_key(msg);

                // If idle and the losing slots are not set yet, choose the next round's three losing slots in advance
                if(!fail_ready && state == IDLE){   // When a coin comes in, set the next round's losing slots in advance
                    make_fail();
                    fail_ready = 1;
                }
            }
        }

        if(btn_flag){                                   // Button debounce (200 ms), only during the joystick game
            btn_flag = 0;
            // Accepted only after the 200 ms debounce and only in the joystick game
            if(timer_check(&last_btn, 200) && state == JOY_MOVE)
            btn_pressed = 1;
        }

        //if(timer_check(&limit_print, 200)) printf("limit(%d) z(%d)\r\n", GPIO_read(LIMIT_PIN), GPIO_read(Z_LIMIT));

        if(state == IDLE){
        // Scan the keypad; at the moment of a press && remain_coin > 0:
        //   remain_coin--, make_fail(), decide win, send G# and C#
        //   state = WAIT_XY;
            game_start();

            // A key was just pressed (not pressed in the last scan), it is 1-6, and there is credit
            if(key != 0 && prev_key == 0 && key >= '1' && key <= '6' && remain_coin > 0){
                pick = key - '0';
                catch_flag = 0;
                remain_coin--;
                if(!fail_ready)
                make_fail();        // Set now only if not set yet
                // Marks that the losing slots chosen in advance are used in this round
                fail_ready = 0;                     // Used in this round

                // Print the chosen number and win or lose to Tera Term (for checking during the demo)
                printf("pick=%lu -> %s\r\n", pick, is_fail(pick) ? "FAIL" : "WIN");   // Lets the developer see the losing numbers
                sprintf(msg, "G%lu", pick);
                send_key(msg);   // Send G# and C#
                // Also send the remaining credit (reduced by one) so the LCD shows it
                sprintf(msg, "C%lu", remain_coin); send_key(msg);
                state = WAIT_XY;
            }
                // G# is the position
                // C# shows the reduced coin count

            // Moving the joystick instead of a number starts the joystick game (no losing slots)
            // Joystick moved instead of a number key, and there is credit
           else if(remain_coin > 0 && joy_dir() != 'S'){
                pick = 0;                       // 0 = joystick game (no number)
                catch_flag = 0;
                remain_coin--;

                printf("[JOY] joystick game start\r\n");
                // Send G0 to MCU2 to start the joystick mode
                send_key("G0");                 // MCU2: start joystick mode
                sprintf(msg, "C%lu", remain_coin); send_key(msg);
                joy_prev = 'S';
                btn_pressed = 0;
                // Save the start time for the 40 s limit
                last_time = msTicks;            // Start the 40 s (JOY_TIME) limit
                state = JOY_MOVE;
            }
            prev_key = key;
        }
        else if(state == JOY_MOVE){
            //  Send JL/JR/JU/JD/JS to MCU2 only when the joystick direction changes
            char d = joy_dir();
            if(d != joy_prev){
                sprintf(msg, "J%c", d);
                send_key(msg);
                joy_prev = d;
            }
            // In the joystick game, stop and lower right away when the button is pressed or 40 s (JOY_TIME) pass (no wait for A)
            // Button pressed or 40 s passed
            if(btn_pressed || (msTicks - last_time) >= JOY_TIME){
                btn_pressed = 0;
                send_key("JS");                 // MCU2: stop XY
                // Start lowering Z right away (does not wait for A)
                z_run_down();
                last_time = msTicks;
                state = Z_DOWN;
            }
        }
        else if(state == WAIT_XY){
            // On A (arrived), start lowering Z
            if(m == 'A'){ // Z goes down
                z_run_down();
                last_time = msTicks;
                state = Z_DOWN;
            }
        }
        else if(state == Z_DOWN){
            // Stop lowering once Z_DOWN_TIME (5 s) has passed
           // if(timer_check(&fsr_print, 200)) printf("fsr is %lu\r\n", fsr);
            // After Z_DOWN_TIME (5 s), let the claw close
            if((msTicks - last_time) >= Z_DOWN_TIME){
                z_brake();
                limit_hit_flag = 0 ;
                limit_hit_time = 0;
                fsr_cnt = 0 ;
                    // Winning round and the claw is not already closed
                    if(!is_fail(pick) && limit_cnt < 2){
                    claw_close();
                    printf("claw close start");
                }else{
                    printf("close skipped");
                }
                last_time = msTicks;
                state = GRAB;
            }
        }
        else if(state == GRAB){
            // Stop the claw when fsr >= threshold or on timeout
            // Losing round: leave it as is
            // Then go back up
            // For debugging
           // if(timer_check(&fsr_print, 200)) printf("fsr is %lu\r\n", fsr);


                // Save the time the limit is first hit
            // Not caught yet, winning round, and the claw limit is pressed for the first time
            if(!catch_flag && !is_fail(pick) && limit_cnt >= 2 && !limit_hit_flag){

                limit_hit_flag = 1;
                limit_hit_time = msTicks;
                printf("[LIMIT] detected\r\n");
            }


            // Winning round: 0.5 s after the claw starts closing, if the FSR stays pressed for 80 ms, the doll is caught
            // Winning round, not caught yet, 0.5 s passed, and FSR at or above the threshold for 8 ticks in a row
            if(!is_fail(pick) && !catch_flag && (msTicks - last_time) >= FSR_IGNORE && fsr_cnt >= FSR_CNT){   // After 0.5 s + 80 ms (8 ticks) in a row
                claw_stop();
                catch_flag = 1;
                last_time = msTicks;
                printf("caught FSRT = %lu\r\n", fsr);
            }
            // Go up 3 s after the catch (because the FSR reading may be weak)
            // 3 s after the catch
            if(catch_flag && (msTicks - last_time) >= 3000){
               // printf("fsr value is = %lu\r\n", fsr);
                printf("[success]go up catch = 1\r\n");
                z_run_up(0.0f);
                up_kicked = 0;
                last_time = msTicks;
                state = Z_UP;
            }
            // No catch flag, winning round, and CLAW_EXTRA_TIME (2 s) after the limit was pressed: stop and go up
            // This is the key part: not caught, winning round, and the limit is hit, so stop


            // Not caught, but winning round and 2 s since the limit was pressed
            else if(!catch_flag && !is_fail(pick) && limit_hit_flag && (msTicks - limit_hit_time)>=CLAW_EXTRA_TIME){
                claw_stop();
                printf("[catch is fail] but limit hit -> go up\r\n");
                z_run_up(0.0f);
                up_kicked = 0;
                last_time = msTicks;
                state = Z_UP;
            } // Not caught by the FSR yet and the time limit has passed, so give up and go up
            // Not caught and the time limit passed (1 s for a losing round, 15 s for a winning round)
            else if(!catch_flag && (msTicks - last_time) >= (is_fail(pick) ? 1000 : CLAW_CLOSE_MAX)){
                claw_stop();
                // Debugging added here
               printf("[FAIL] CLOSE TIMEOUT: %lu ms\r\n",
               msTicks - last_time);
                z_run_up(0.0f);
                up_kicked = 0;
                last_time = msTicks;
                state = Z_UP;
            }
        }
        else if(state == Z_UP){
            // Send U when it reaches the top
            // When going up, 100% for the first 100 ms (UP_KICK), then UP_DUTY (80%)
            // Still in the kick and 100 ms passed: lower the duty to 0.2 (80% power)
            if(!up_kicked && (msTicks - last_time) >= UP_KICK){
                PWM_duty(Z_PWM, UP_DUTY);
                up_kicked = 1;
            }
            // When the Z limit is hit, move down for 0.1 s (Z_BACK_TIME) (Z_BACK) to avoid pushing past the top and to check the limit works
            // Z limit pressed for 2 ticks in a row
            if(z_limit_cnt >= 2){
                z_run_down();
                last_time = msTicks;
                state = Z_BACK;
                printf("[Z] top limit -> down 1s\r\n");
            }
            // Stop after Z_UP_MAX even if the limit is not pressed (safety in case the Z limit fails)
            else if((msTicks - last_time) >= Z_UP_MAX){
                z_brake();
                printf("[Z] limit not hit, timeout stop\r\n");
                // Send U (raised) to MCU2 to start moving to the exit
                send_key("U");
                state = WAIT_EXIT;
            }
        }
        else if(state == Z_BACK){
            // After moving down for 0.1 s (Z_BACK_TIME), stop and send U
            if((msTicks - last_time) >= Z_BACK_TIME){
                z_brake();
                send_key("U");
                state = WAIT_EXIT;
            }
        }
        else if(state == WAIT_EXIT){
            // The claw must open at the exit
            if(m == 'E'){
                // Open the claw at the exit
                // Winning round
                if(!is_fail(pick)){
                    claw_open();
                    last_time = msTicks;
                    // Move to the next state
                    state = RELEASE;

                }else{ // Losing round: nothing to do.
                    // In a losing round the claw is already open, so send R right away
                    send_key("R");
                    state = WAIT_RESULT;
                }
            }
        }
        else if(state == RELEASE){
            // After CLAW_OPEN_TIME, send R to tell MCU2 the claw is open and to check the exit
            if((msTicks - last_time) >= CLAW_OPEN_TIME){
                claw_stop();
                // Send R (released) to MCU2 to start the exit IR check
                send_key("R");
                state = WAIT_RESULT;
            }
        }
        else if(state == WAIT_RESULT){
            // Wait for MCU2's answer
            // Got F (fail) in a winning number-game round (the machine missed the doll)
            if(m == 'F' && !is_fail(pick) && pick != 0){   // No refund in the joystick game (pick=0)
                // Not the customer's fault, so give the credit back
                remain_coin++;
                sprintf(msg, "C%lu", remain_coin);
                send_key(msg);
            }
            // On D (back home)
            if(m == 'D'){
                // In a winning round the claw has closed
                if(!is_fail(pick)){ // If the claw was used, home it and reset
                    printf("[HOME] close\r\n");
                    // Claw limit not pressed yet
                    if(limit_cnt < 2)
                    claw_close();
                    last_time = msTicks;
                    state = CLAW_HOME_CLOSE;
                }else{
                    state = IDLE; // Back to IDLE: a losing round, so the claw was not closed
                    if(remain_coin > 0 && !fail_ready){ // If credit remains, set the next round's losing slots in advance
                        make_fail();
                        fail_ready = 1;
                    }
                }
            }
        }// After a winning round, home the claw: close until the limit is hit
        else if(state == CLAW_HOME_CLOSE){
            // limit_cnt must be 2 or more because the switch chatters, so this makes it certain.
            // Limit pressed for 2 ticks in a row, or 15 s passed
            if(limit_cnt >= 2 || (msTicks - last_time) >= CLAW_HOME_MAX){
                claw_stop();
                printf("[HOME] open\r\n");
                // Check here whether it is opening.

                claw_open();
                last_time = msTicks;
                state = CLAW_HOME_OPEN;
            }
        } // How long to open:
        // CLAW_HOME_OPEN: open for a fixed time so the claw always ends at the same opening
        else if(state == CLAW_HOME_OPEN){
            // claw home open time is set to 8 s now
            if((msTicks - last_time) >= CLAW_HOME_OPEN_TIME){
                claw_stop();
                printf("[HOME] done\r\n");
                state = IDLE;
                if(remain_coin > 0 && !fail_ready){
                    make_fail();
                    fail_ready = 1;
                }
            }
        }
    }
}

// ---------void game start-------------
void game_start(void){
    key = 0;
    for(int r = 0; r < 4; r++){
        GPIO_write(rowPin[r], LOW);            // Only this row LOW
        // Short wait until the signal settles
        for(key_time = 0; key_time < 50; key_time++);
        for(int c = 0; c < 3; c++){
            // A column reading 0 means the key at this row and column is pressed
            if(GPIO_read(colPin[c]) == 0) key = keymap[r][c];   // 0 when pressed
        }
        GPIO_write(rowPin[r], HIGH); // Set the row back to HIGH
    }
}

// Send a message to MCU2 (G#, C#, J?, U, R, etc. with \r added, over USART1)
void send_key(const char *msg){
    char buf[20];
    // Add \r to the end. MCU2 reads up to \r as one message
    sprintf(buf, "%s\r", msg);
    USART1_write((uint8_t *)buf, strlen(buf));
    printf("KEY %s is sent\r\n", msg);
}

// Choose losing slots at random
void make_fail(void){
    uint32_t num[6];    //6
    // Put numbers 1 to 6 in the array
    for(int i = 0; i < 6; i++) num[i] = i + 1;
    // From the back, one by one (Fisher-Yates shuffle)
    for(int i = 5; i > 0; i--){
        // Swap i and a random j
        int j = rand() % (i + 1);
        uint32_t tmp = num[i];
        num[i] = num[j];
        num[j] = tmp;
    }
    // The first three numbers of the shuffled array are the losing slots
    for(int i = 0; i < 3; i++) fail[i] = num[i];
    // Show the losing numbers in my STM terminal
    printf("[NEXT] fail: %lu %lu %lu  fail number\r\n", fail[0], fail[1], fail[2]);   // See the losing slots before a number is pressed
}

int is_fail(uint32_t num){
    // Number 0 (joystick game)
    if(num == 0)
        return 0;                 // No losing slots in the joystick game
    for(int i = 0; i < 3; i++){
        if(fail[i] == num) return 1;       // Lose
    }
    return 0;                              // Win
}

// Joystick direction: L/R/U/D, S at center
char joy_dir(void){
    if(joy_x < JOY_LOW)  return 'R';   // Pushing right lowers the value, so R
    if(joy_x > JOY_HIGH) return 'L';   // Pushing left raises the value, so L
    if(joy_y < JOY_LOW)  return 'U';
    if(joy_y > JOY_HIGH) return 'D';
    return 'S';
}

// ----- interrupts -----
// Overall timer handling
void TIM4_IRQHandler(void){
    if(is_UIF(TIM4)){
        tick_flag = 1;
        clear_UIF(TIM4);
    }
}

// My Tera Term (type A E S F D instead of MCU2 to test)
// USART2 receive interrupt: type A, E, S, F, D in Tera Term to test without MCU2
void USART2_IRQHandler(void){
    if(is_USART2_RXNE()){
        char c = USART2_read();
        if(c != '\r' && c != '\n'){
            uint8_t next = (q_head + 1) % 16;
            if(next != q_tail){
                answer_q[q_head] = c;
                q_head = next;
            }
        }
    }
}

// Read from the other MCU
void USART1_IRQHandler(void){                // From MCU2
    // A character arrived or an overrun occurred (overrun must be handled too, or reception stops)
    if(USART1->SR & (USART_SR_RXNE | USART_SR_ORE)){   // Also handle ORE (overrun) so reception does not stop
        char c = USART_read(USART1);
        // Keep only A, E, S, F, D sent by MCU2 and drop the rest
        if(c == 'A' || c == 'E' || c == 'S' || c == 'F' || c == 'D'){   // Accept only characters MCU2 sends
            uint8_t next = (q_head + 1) % 16;
            if(next != q_tail){ answer_q[q_head] = c; q_head = next; }
        }
    }
}

void ADC_IRQHandler(void){
    if(is_ADC_JEOC()){
        // Store the first channel as the FSR value
        fsr   = JADC_read(1);    // If it stays 0, use JADC_read(0)
        joy_x = JADC_read(2);    // Joystick X
        joy_y = JADC_read(3);    // Joystick Y
        clear_ADC_JEOC();
    }
}

void EXTI0_IRQHandler(void){
    if(is_pending_EXTI(IR_COIN)){
        coin_flag = 1;
        clear_pending_EXTI(IR_COIN);
    }
}

// Grab button for the joystick game (PB8/EXTI8)
void EXTI9_5_IRQHandler(void){
    if(is_pending_EXTI(BTN)){
         btn_flag = 1;
         clear_pending_EXTI(BTN);
        }

}