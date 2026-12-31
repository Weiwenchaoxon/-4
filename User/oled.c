#include "debug.h"
#include "oled.h"
#include <string.h>

#define SCL GPIO_Pin_6
#define SDA GPIO_Pin_7
static uint8_t address;  // 7 位地址，0 表示未检测到屏幕

// 软件 I2C，开漏输出。写 1 时由上拉电阻拉高。
static void Line(uint16_t pin, int high)
{
    GPIO_WriteBit(GPIOB, pin, high ? Bit_SET : Bit_RESET);
    Delay_Us(5);
}

static int WriteByte(uint8_t data)
{
    for (int i = 0; i < 8; i++) {
        Line(SDA, data & 0x80);
        Line(SCL, 1);
        Line(SCL, 0);
        data <<= 1;
    }
    Line(SDA, 1);
    Line(SCL, 1);
    int ack = !GPIO_ReadInputDataBit(GPIOB, SDA);
    Line(SCL, 0);
    return ack;
}

// 起始前和停止后两条线都应回到高电平，避免把 SDA 卡低误判为应答。
static int Bus_Idle(void)
{
    return GPIO_ReadInputDataBit(GPIOB, SCL) && GPIO_ReadInputDataBit(GPIOB, SDA);
}

static int Send(uint8_t control, const uint8_t *data, unsigned length)
{
    if (!Bus_Idle()) return 0;
    Line(SDA, 0);
    Line(SCL, 0);
    int ok = WriteByte(address << 1) && WriteByte(control);
    for (unsigned i = 0; ok && i < length; i++)
        ok = WriteByte(data[i]);
    Line(SDA, 0);
    Line(SCL, 1);
    Line(SDA, 1);
    return ok && Bus_Idle();
}

static uint8_t frame[8][128];

// 重新上电或传输中断后，释放 SDA 并产生停止条件。
static void Bus_Reset(void)
{
    Line(SDA, 1);
    for (int i = 0; i < 9 && !GPIO_ReadInputDataBit(GPIOB, SDA); i++) {
        Line(SCL, 0);
        Line(SCL, 1);
    }
    Line(SCL, 0);
    Line(SDA, 0);
    Line(SCL, 1);
    Line(SDA, 1);
}

void OLED_Init(void)
{
    GPIO_InitTypeDef pin = {0};
    pin.GPIO_Pin = SCL | SDA;
    pin.GPIO_Speed = GPIO_Speed_10MHz;
    pin.GPIO_Mode = GPIO_Mode_Out_OD;
    GPIO_SetBits(GPIOB, SCL | SDA);
    GPIO_Init(GPIOB, &pin);
    address = 0;
}

static int Start_Screen(void)
{
    // SSD1306 128x64，使用与前面课程实验相同的页寻址和电压参数。
    static const uint8_t init[] = {
        0xAE, 0xD5,0x80, 0xA8,63, 0xD3,0, 0x40, 0x8D,0x14,
        0x20,2, 0xA1, 0xC8, 0xDA,0x12, 0x81,0x70, 0xD9,0xF1,
        0xDB,0x20, 0xA4, 0xA6, 0x2E
    };
    Bus_Reset();
    if (!Bus_Idle()) return 0;
    address = 0x3C;
    if (Send(0, init, sizeof(init))) return 1;
    address = 0x3D;
    return Send(0, init, sizeof(init));
}

// 每次只发 16 列，逐段指定页和列。失败时在原位置重写该段。
static int Write_Page(unsigned page)
{
    for (unsigned x = 0; x < 128; x += 16) {
        uint8_t pos[] = {0xB0 + page, x & 15, 0x10 | (x >> 4)};
        int ok = 0;
        for (int attempt = 0; attempt < 2 && !ok; attempt++) {
            ok = Send(0, pos, sizeof(pos)) && Send(0x40, &frame[page][x], 16);
        }
        if (!ok) return 0;
    }
    return 1;
}

static int Refresh(void)
{
    const uint8_t on = 0xAF;
    int full = (address == 0);
    if (full && !Start_Screen()) return 0;

    // 先更新次数，再更新颜色。标题和空白页仅在初始化或恢复通信时写入。
    if (!Write_Page(5) || !Write_Page(6)) return 0;
    if (!Write_Page(1) || !Write_Page(2)) return 0;
    if (full) {
        if (!Write_Page(0) || !Write_Page(3) ||
            !Write_Page(4) || !Write_Page(7)) return 0;
    }
    return Send(0, &on, 1);
}

// 主循环空闲时重发最新画面，不改变拍手次数。
void OLED_Retry(void)
{
    if (!address && !Refresh()) address = 0;
}

// 5x7 点阵，每个字节是一列，最低位在上方。
static const char letters[] = "0123456789ABCDEFGILNOPRSTUWY";
static const uint8_t font[][5] = {
    {62,81,73,69,62}, {0,66,127,64,0}, {66,97,81,73,70},
    {33,65,69,75,49}, {24,20,18,127,16}, {39,69,69,69,57},
    {60,74,73,73,48}, {1,113,9,5,3}, {54,73,73,73,54},
    {6,73,73,41,30},
    {126,17,17,17,126}, {127,73,73,73,54}, {62,65,65,65,34},
    {127,65,65,34,28}, {127,73,73,73,65}, {127,9,9,9,1},
    {62,65,73,73,122}, {0,65,127,65,0}, {127,64,64,64,64},
    {127,2,4,8,127}, {62,65,65,65,62}, {127,9,9,9,6},
    {127,9,25,41,70}, {70,73,73,73,49}, {1,1,127,1,1},
    {63,64,64,64,63}, {63,64,56,64,63}, {7,8,112,8,7}
};

static void Text(unsigned page, const char *s, unsigned scale)
{
    uint8_t (*pixels)[128] = &frame[page];
    unsigned x = (128 - strlen(s) * 6 * scale) / 2;
    while (*s) {
        const char *p = strchr(letters, *s++);
        if (!p) continue;
        for (int col = 0; col < 5; col++) {
            uint8_t bits = font[p - letters][col];
            if (scale == 1) {
                pixels[0][x++] = bits;
            } else {
                uint16_t large = 0;
                for (int y = 0; y < 7; y++)
                    if (bits & (1 << y))
                        large |= 3 << (2 * y);
                pixels[0][x] = pixels[0][x+1] = large & 255;
                pixels[1][x] = pixels[1][x+1] = large >> 8;
                x += 2;
            }
        }
        x += scale;
    }

}

void OLED_Show(const char *name, uint32_t count)
{
    memset(frame, 0, sizeof(frame));
    Text(0, "COLOR", 1);
    Text(4, "CLAPS", 1);
    char digits[11] = {0};
    int i = 10;
    do {
        digits[--i] = '0' + count % 10;
        count /= 10;
    } while (count);
    Text(1, name, 2);
    Text(5, &digits[i], 2);

    if (!Refresh()) {
        address = 0;
        Delay_Ms(40);
        OLED_Retry();
    }
}

