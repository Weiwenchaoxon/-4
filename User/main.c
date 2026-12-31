#include "debug.h"
#include "oled.h"

// 手动设置拍手时 DO 的电平：0 = 低电平触发，1 = 高电平触发。
#define KY038_ACTIVE_LEVEL 0
#if KY038_ACTIVE_LEVEL != 0 && KY038_ACTIVE_LEVEL != 1
#error "KY038_ACTIVE_LEVEL must be 0 or 1"
#endif

#define BEEP_MS  500   // 提示音持续 0.5 秒
#define LOCK_MS  180   // 接受一次拍手后，忽略这段时间内的重复触发
#define QUIET_MS 40    // 下次拍手前需连续安静的时间，可与锁定时间重叠

// 渐变时长（毫秒）。只需修改 FADE_MS 这一行，重新编译下载。
#define FADE_FAST    300
#define FADE_NORMAL  600
#define FADE_SLOW   1000
#define FADE_MS     FADE_NORMAL
#if FADE_MS <= 0
#error "FADE_MS must be positive"
#endif

typedef struct {
    const char *name;
    uint16_t red, green, blue;  // PWM 占空比，0~1000
    uint16_t hz;
} Color;

static const Color colors[] = {
    {"RED",    750,   0,   0,  600},
    {"ORANGE", 800, 160,   0,  760},
    {"YELLOW", 650, 620,   0,  920},
    {"GREEN",    0, 800,   0, 1080},
    {"CYAN",     0, 650, 750, 1240},
    {"BLUE",     0,   0, 850, 1400},
    {"PURPLE", 520,   0, 800, 1560}
};

// 主循环提交下一种颜色，TIM2 中断同时启动渐变和提示音。
static const Color *volatile color_request;
static volatile uint8_t clap_pending;  // 写屏期间也能保留一次有效拍手

static void Hardware_Init(void)
{
    GPIO_InitTypeDef pin = {0};
    EXTI_InitTypeDef sound = {0};
    TIM_TimeBaseInitTypeDef base;
    TIM_OCInitTypeDef pwm;

    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOA | RCC_APB2Periph_GPIOB |
                           RCC_APB2Periph_AFIO, ENABLE);
    RCC_APB1PeriphClockCmd(RCC_APB1Periph_TIM2 | RCC_APB1Periph_TIM3, ENABLE);

    pin.GPIO_Pin = GPIO_Pin_0;
    pin.GPIO_Mode = GPIO_Mode_IPU;
    GPIO_Init(GPIOB, &pin);

    // EXTI0 只记录 PB0 的有效边沿，不开启它的 CPU 中断。
    GPIO_EXTILineConfig(GPIO_PortSourceGPIOB, GPIO_PinSource0);
    sound.EXTI_Line = EXTI_Line0;
    sound.EXTI_Mode = EXTI_Mode_Interrupt;
    sound.EXTI_Trigger = KY038_ACTIVE_LEVEL ? EXTI_Trigger_Rising : EXTI_Trigger_Falling;
    sound.EXTI_LineCmd = ENABLE;
    EXTI_Init(&sound);

    pin.GPIO_Mode = GPIO_Mode_AF_PP;
    pin.GPIO_Speed = GPIO_Speed_50MHz;
    pin.GPIO_Pin = GPIO_Pin_0 | GPIO_Pin_1 | GPIO_Pin_2;
    GPIO_Init(GPIOA, &pin);
    pin.GPIO_Pin = GPIO_Pin_1;
    GPIO_Init(GPIOB, &pin);

    // 模板 APB1 分频为 2，定时器时钟等于系统时钟，分频后每秒计数一百万次。
    TIM_TimeBaseStructInit(&base);
    base.TIM_Prescaler = SystemCoreClock / 1000000 - 1;
    base.TIM_Period = 999;
    TIM_TimeBaseInit(TIM2, &base);
    TIM_TimeBaseInit(TIM3, &base);

    TIM_OCStructInit(&pwm);
    pwm.TIM_OCMode = TIM_OCMode_PWM1;
    pwm.TIM_OutputState = TIM_OutputState_Enable;
    pwm.TIM_OCPolarity = TIM_OCPolarity_High;
    pwm.TIM_Pulse = 0;
    TIM_OC1Init(TIM2, &pwm);  // PA0 红
    TIM_OC2Init(TIM2, &pwm);  // PA1 绿
    TIM_OC3Init(TIM2, &pwm);  // PA2 蓝
    // 三路新占空比在同一个 PWM 周期开始时生效。
    TIM_OC1PreloadConfig(TIM2, TIM_OCPreload_Enable);
    TIM_OC2PreloadConfig(TIM2, TIM_OCPreload_Enable);
    TIM_OC3PreloadConfig(TIM2, TIM_OCPreload_Enable);
    TIM_OC4Init(TIM3, &pwm);  // PB1 蜂鸣器
    TIM_Cmd(TIM2, ENABLE);
    TIM_Cmd(TIM3, ENABLE);
    NVIC_EnableIRQ(TIM2_IRQn);
}

static void Set_RGB(uint16_t red, uint16_t green, uint16_t blue)
{
    TIM_SetCompare1(TIM2, red);
    TIM_SetCompare2(TIM2, green);
    TIM_SetCompare3(TIM2, blue);
}

// 线性混合：起点的权重逐渐降低，终点的权重逐渐升高。
static uint16_t Mix(uint16_t from, uint16_t to, unsigned ms)
{
    return (from * (FADE_MS - ms) + to * ms + FADE_MS / 2) / FADE_MS;
}

// 每 1 ms 检查一次，提示音和写屏期间也照常计时。
static void Check_Clap(void)
{
    static unsigned lock_left = 0;
    static unsigned quiet = 0;
    if (clap_pending) return;  // 等主循环接收，再开始下一轮消抖
    if (lock_left) lock_left--;

    // EXTI 保留短脉冲，直接读取 PB0 则能识别持续的声音。
    if (EXTI_GetFlagStatus(EXTI_Line0) == SET ||
        GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_0) == KY038_ACTIVE_LEVEL) {
        EXTI_ClearFlag(EXTI_Line0);
        if (!lock_left && quiet >= QUIET_MS) {
            clap_pending = 1;
            lock_left = LOCK_MS;
        }
        quiet = 0;  // 回声也会打断连续安静时间
    } else if (quiet < QUIET_MS) {
        quiet++;
    }
}

// TIM3 在 PB1 输出占空比约 50% 的方波，不在这里延时。
static void Start_Beep(uint16_t hz)
{
    uint16_t period = (1000000u + hz / 2) / hz;
    TIM_SetAutoreload(TIM3, period - 1);
    TIM_SetCounter(TIM3, 0);
    TIM_SetCompare4(TIM3, period / 2);
}

// 每 1 ms 检查声音、控制提示音时长和更新渐变。
void TIM2_IRQHandler(void) __attribute__((interrupt("WCH-Interrupt-fast")));
void TIM2_IRQHandler(void)
{
    static const Color *target;
    static uint16_t red, green, blue;
    static unsigned elapsed;
    static unsigned beep_left;

    TIM_ClearITPendingBit(TIM2, TIM_IT_Update);
    Check_Clap();
    // 提示音独立计时，即使 300 ms 的快速渐变已结束也能按时关断。
    if (beep_left && --beep_left == 0)
        TIM_SetCompare4(TIM3, 0);

    if (color_request) {
        target = color_request;
        color_request = NULL;
        Start_Beep(target->hz);
        beep_left = BEEP_MS;  // 再次有效拍手时切换频率并重新计时
        // 读取当前 PWM 比较值。渐变中再次拍手也能从当前亮度接着变。
        red = TIM_GetCapture1(TIM2);
        green = TIM_GetCapture2(TIM2);
        blue = TIM_GetCapture3(TIM2);
        elapsed = 0;
    }
    if (!target) return;

    elapsed++;
    Set_RGB(Mix(red, target->red, elapsed),
            Mix(green, target->green, elapsed),
            Mix(blue, target->blue, elapsed));
    if (elapsed == FADE_MS) target = NULL;
}

static void Wait_For_Clap(void)
{
    unsigned retry_ms = 0;
    while (!clap_pending) {
        __WFI();  // 休眠至下一次定时器中断
        if (++retry_ms >= 500 && !clap_pending) {
            retry_ms = 0;
            OLED_Retry();  // 上次写屏失败时才重试，无需再次拍手
        }
    }
    clap_pending = 0;
}

// 独立测试同一组 PWM 输出，不依赖声音模块和屏幕，不计入拍手次数。
static void RGB_Test(void)
{
    Set_RGB(800, 0, 0);
    Delay_Ms(600);
    Set_RGB(0, 800, 0);
    Delay_Ms(600);
    Set_RGB(0, 0, 800);
    Delay_Ms(600);
    Set_RGB(0, 0, 0);
}

int main(void)
{
    uint32_t count = 0;
    unsigned index = 0;
    SystemCoreClockUpdate();
    Delay_Init();
    Hardware_Init();
    RGB_Test();
    OLED_Init();
    OLED_Show("OFF", count);
    // 提示音、写屏和消抖期间也要继续渐变。
    EXTI_ClearFlag(EXTI_Line0);
    TIM_ClearITPendingBit(TIM2, TIM_IT_Update);
    TIM_ITConfig(TIM2, TIM_IT_Update, ENABLE);

    while (1) {
        Wait_For_Clap();
        const Color *color = &colors[index];
        count++;
        color_request = color;
        OLED_Show(color->name, count);

        index++;
        if (index == sizeof(colors) / sizeof(colors[0]))
            index = 0;
    }
}

