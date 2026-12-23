/*
 * 智能密码锁主程序（STM32F103C8 + uC/OS-II）
 * 课程设计 · 独立完成
 * 功能：4 位密码开锁（虚位密码后缀匹配）、修改密码、Flash 掉电保存、
 *       2 分钟内错 3 次锁定报警；按键扫描与 LCD 显示分属两个 RTOS 任务，
 *       通过消息队列传递键值；仿真中用 USART1 虚拟终端模拟遥控输入。
 */
#include "stm32f10x.h"
#include <string.h> 
#include "stm32f10x_flash.h"
#include "includes.h"  

/* ================= uC/OS-II 任务与资源定义 ================= */
// 任务优先级 
#define TASK_KEY_PRIO       5   // 任务1：按键扫描 (优先级最高，防漏键)
#define TASK_LCD_PRIO       6   // 任务2：LCD与逻辑处理

// 任务堆栈大小
#define TASK_KEY_STK_SIZE   128
#define TASK_LCD_STK_SIZE   256
#define TASK_IR_STK_SIZE    128

// 任务堆栈定义
OS_STK Task_Key_Stk[TASK_KEY_STK_SIZE];
OS_STK Task_LCD_Stk[TASK_LCD_STK_SIZE];

// 消息队列定义 
#define KEY_QUEUE_SIZE      10
void *Key_Queue_Msg[KEY_QUEUE_SIZE];
OS_EVENT *Key_Queue;

/* ================= 全局变量 ================= */
#define PWD_LEN  4   // 密码位数（4位密码）,可按偶数改，最大不超过16，原因如下MAX_DISP
#define MAX_DISP 16   // LCD 单行最大显示字符数
#define PWD_FLASH_ADDR  0x0800FC00

int sys_mode = 1;      // 1:开锁模式 | 2:修改密码-验证旧密码 | 3:修改密码-输入新密码
uint8_t system_locked = 0;           // 系统锁定标志位 (0:未锁定, 1:已锁定)
INT32U lock_start_time = 0;          // 使用 OSTime 记录锁定时间
#define WINDOW_TIME_TICKS  12000  // 观察窗口：2分钟 (120秒 * 1000)
#define LOCK_TIME_TICKS    12000  // 锁定时间：2分钟 (120秒 * 1000)
INT32U first_error_tick = 0; //记录第一次输错密码时的系统时间


uint8_t error_count = 0; //错误次数
uint8_t current_pwd[PWD_LEN] = {1, 2, 3, 4};  // 初始密码 1234
uint8_t input_buf[MAX_DISP];                      // 输入缓冲区
uint8_t input_count = 0;                          // 当前输入位数

/* ================= 引脚宏定义 ================= */
#define LCD_RS_0   GPIO_ResetBits(GPIOB, GPIO_Pin_0)
#define LCD_RS_1   GPIO_SetBits(GPIOB, GPIO_Pin_0)
#define LCD_EN_0   GPIO_ResetBits(GPIOB, GPIO_Pin_1)
#define LCD_EN_1   GPIO_SetBits(GPIOB, GPIO_Pin_1)


volatile uint32_t usTicks = 0;
// 注意：在 RTOS 中，底层短暂延时可以使用简单的 for 循环，但长延时必须用 OSTimeDly
void Delay_us(uint32_t us) {
    volatile uint32_t i;
    for(i = 0; i < us * 8; i++); // 粗略微秒延时
}

void SysTick_Init(void)
{
	RCC_ClocksTypeDef clocks;
	RCC_GetClocksFreq(&clocks);
    usTicks = clocks.SYSCLK_Frequency / 1000000;//ucTicks=72000000/100000=72
	SysTick_Config(SystemCoreClock /OS_TICKS_PER_SEC);  	//滴答时钟定时周期为1ms	
}	

// ===== 串口初始化 (模拟红外遥控) =====
void USART1_IR_Sim_Init(void) {

    USART_InitTypeDef USART_InitStruct;
    NVIC_InitTypeDef NVIC_InitStruct;

 
    // USART1 配置 
    USART_InitStruct.USART_BaudRate = 9600;//9600 波特率
    USART_InitStruct.USART_WordLength = USART_WordLength_8b;//数据字长8 位
    USART_InitStruct.USART_StopBits = USART_StopBits_1;//1 停止位
    USART_InitStruct.USART_Parity = USART_Parity_No;//无奇偶校验
    USART_InitStruct.USART_HardwareFlowControl = USART_HardwareFlowControl_None;//禁用硬件流控
    USART_InitStruct.USART_Mode = USART_Mode_Rx | USART_Mode_Tx;//串口模式为同时启用接收 (Rx) 和发送(TX)
    USART_Init(USART1, &USART_InitStruct);

    // 开启接收中断并配置 NVIC
    USART_ITConfig(USART1, USART_IT_RXNE, ENABLE);
    NVIC_InitStruct.NVIC_IRQChannel = USART1_IRQn;//设置中断通道为 USART1 全局中断
    NVIC_InitStruct.NVIC_IRQChannelPreemptionPriority = 0; //抢占优先级0
    NVIC_InitStruct.NVIC_IRQChannelSubPriority = 0;//子优先级为 0
    NVIC_InitStruct.NVIC_IRQChannelCmd = ENABLE;
    NVIC_Init(&NVIC_InitStruct);

    USART_Cmd(USART1, ENABLE);
}

// ===== 任务3遥控模拟 (串口模拟) =====
extern OS_EVENT *Key_Queue;

void USART1_IRQHandler(void) {
	static uint8_t ok_state;
    if (USART_GetITStatus(USART1, USART_IT_RXNE) != RESET) {
        uint8_t ch = USART_ReceiveData(USART1);
        
        
        if (ch >= '0' && ch <= '9') {
            OSQPost(Key_Queue, (void *)(ch - '0')); // 数字键立即触发
        }
        else if (ch == '*') {
            OSQPost(Key_Queue, (void *)10); // * 键（后退）立即触发
        }
        else if (ch == '#') {
            OSQPost(Key_Queue, (void *)12); // # （修改密码）键立即触发
        }
        // 忽略回车符和换行符（避免干扰）
        else if (ch == 0x0D || ch == 0x0A) {
            
        }
        // 【可选】处理 OK 字符串（需连续输入）
        else if (ch == 'O' || ch == 'o') {
            ok_state = 0;
            ok_state = 1; // 标记收到 O
        }
        else if (ch == 'K' || ch == 'k') {
            if (ok_state == 1) {
                OSQPost(Key_Queue, (void *)11); // 触发 OK（确认键）
            }
            ok_state = 0; // 重置状态
        }
        
        USART_ClearITPendingBit(USART1, USART_IT_RXNE);
    }
}

void GPIO_Configuration(void) {
 
    GPIO_InitTypeDef GPIO_InitStructure;
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOA | RCC_APB2Periph_GPIOB | RCC_APB2Periph_AFIO| RCC_APB2Periph_USART1, ENABLE);
    
    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_0 | GPIO_Pin_1 | GPIO_Pin_2 | GPIO_Pin_3 |
                                  GPIO_Pin_4 | GPIO_Pin_5 | GPIO_Pin_6 | GPIO_Pin_7 | GPIO_Pin_8;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_Out_PP;//推挽输出
    GPIO_InitStructure.GPIO_Speed = GPIO_Speed_50MHz;
    GPIO_Init(GPIOA, &GPIO_InitStructure);
    
    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_15; // 蜂鸣器
		GPIO_InitStructure.GPIO_Mode =GPIO_Mode_Out_PP;
		GPIO_InitStructure.GPIO_Speed = GPIO_Speed_50MHz;
    GPIO_Init(GPIOA, &GPIO_InitStructure);
    
    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_0 | GPIO_Pin_1; // LCD RS/EN
    GPIO_Init(GPIOB, &GPIO_InitStructure);
    
    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_2 | GPIO_Pin_3 | GPIO_Pin_4 | GPIO_Pin_5 | 
                                  GPIO_Pin_6 | GPIO_Pin_7 | GPIO_Pin_8 | GPIO_Pin_9 | 
                                  GPIO_Pin_10 | GPIO_Pin_11 | GPIO_Pin_12 | GPIO_Pin_13 | GPIO_Pin_14;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_IPU; // 按键上拉输入
    GPIO_Init(GPIOB, &GPIO_InitStructure);
    
    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_14; // PA14 重置键
    GPIO_Init(GPIOA, &GPIO_InitStructure);
    
    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_15; // PB15 开锁指示
    GPIO_InitStructure.GPIO_Mode =GPIO_Mode_Out_PP;
		GPIO_InitStructure.GPIO_Speed = GPIO_Speed_50MHz;
    GPIO_Init(GPIOB, &GPIO_InitStructure);
		
		// 2. PA9 (TX) 复用推挽输出, PA10 (RX) 浮空输入
    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_9;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_AF_PP;
    GPIO_InitStructure.GPIO_Speed = GPIO_Speed_50MHz;
    GPIO_Init(GPIOA, &GPIO_InitStructure);

    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_10;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_IN_FLOATING;
    GPIO_Init(GPIOA, &GPIO_InitStructure);
}
//LCD写命令函数
void LCD_Write_Cmd(uint8_t cmd) {
    uint16_t temp;
    LCD_RS_0;         // RS=0，选择指令寄存器
	 // 将 cmd 写入 PA0~PA7，同时保留 PA8~PA15 的状态不变
    temp = GPIO_ReadOutputData(GPIOA);
    temp = (temp & 0xFF00) | cmd;
    GPIO_Write(GPIOA, temp);
	
    LCD_EN_1;// EN 拉高
		Delay_us(10); 
		LCD_EN_0; // EN 拉低，LCD 在下降沿读取数据
		Delay_us(10); 
}
//LCD写数据函数
void LCD_Write_Data(uint8_t data) {
    uint16_t temp;
    LCD_RS_1;         // RS=1，选择数据寄存器
    temp = GPIO_ReadOutputData(GPIOA);
    temp = (temp & 0xFF00) | data;
    GPIO_Write(GPIOA, temp);
    LCD_EN_1; Delay_us(10); LCD_EN_0; Delay_us(10);
}
//LCD 初始化函数
void LCD_Init(void) {
    LCD_RS_1;
		LCD_EN_0;
    OSTimeDly(15); // 上电等待,确保 LCD 内部复位完成
    LCD_Write_Cmd(0x38); // 功能设置：8位数据接口，2行显示，5x7点阵
		OSTimeDly(5);
    LCD_Write_Cmd(0x38); // 重复发送确保稳定
		OSTimeDly(5);
    LCD_Write_Cmd(0x38); 
	
    LCD_Write_Cmd(0x0C); // 开显示，关光标 (如需光标闪烁改为 0x0F)
    LCD_Write_Cmd(0x06); // 输入方式：读写后地址自动加1，画面不移动
    LCD_Write_Cmd(0x01); // 清屏指令
    OSTimeDly(2); 
}
//LCD设置光标位置
void LCD_Set_Cursor(uint8_t row, uint8_t col) {
    uint8_t address = (row == 0) ? (0x80 + col) : (0x80 + 0x40 + col);// 第一行地址：0x80 ~ 0x8F 第二行地址：0xC0 ~ 0xCF
    LCD_Write_Cmd(address);
}
//LCD显示字符串
void LCD_Show_String(uint8_t row, uint8_t col, char *str) {
    LCD_Set_Cursor(row, col);
    while (*str != '\0') LCD_Write_Data(*str++);
}

void LCD_Clear(void) {
    LCD_Write_Cmd(0x01);
    OSTimeDly(5); 
}

/* ================= Flash 读写函数  ================= */
// Flash 掉电保存：写入密码 
void Save_Password_To_Flash(uint8_t *pwd, uint8_t len) {
    
    uint16_t temp_data;
    FLASH_Unlock();  // 1. 解锁 Flash
    FLASH_ErasePage(PWD_FLASH_ADDR); // 2. 擦除该页（Flash 写入前必须擦除，擦除后所有位变为 0xFFFF）
	  // 3. 写入密码数据
    // 将 4 个字节的密码打包成 2 个 16 位半字写入
    // 第 1 个半字：pwd[0] 和 pwd[1]
    temp_data = (pwd[0] << 8) | pwd[1];
    FLASH_ProgramHalfWord(PWD_FLASH_ADDR, temp_data);
		// 第 2 个半字：pwd[2] 和 pwd[3]
    temp_data = (pwd[2] << 8) | pwd[3];
    FLASH_ProgramHalfWord(PWD_FLASH_ADDR + 2, temp_data);
		// 4. 写入一个"标记"，表示已经保存过密码（用于首次上电判断）
    // 用 0xAA55 作为标记，有效防止干扰，写入到 PWD_FLASH_ADDR + 4 的位置
    FLASH_ProgramHalfWord(PWD_FLASH_ADDR + 4, 0xAA55);
    FLASH_Lock();  // 5. 锁定 Flash
}
//Flash 掉电保存：读取密码
uint8_t Load_Password_From_Flash(uint8_t *pwd, uint8_t len) {
    
    uint16_t temp_data, mark;
	// 1. 先读取标记位，判断是否曾经保存过密码
    mark = *(uint16_t *)(PWD_FLASH_ADDR + 4);
    if (mark != 0xAA55) return 0;   // 标记不对，说明是首次使用或 Flash 数据无效，返回 0 表示未读取到
    temp_data = *(uint16_t *)(PWD_FLASH_ADDR);// 2. 读取密码数据
    // 第 1 个半字：pwd[0] 和 pwd[1]
    pwd[0] = (temp_data >> 8) & 0xFF; pwd[1] = temp_data & 0xFF;
	 // 第 2 个半字：pwd[2] 和 pwd[3]
    temp_data = *(uint16_t *)(PWD_FLASH_ADDR + 2);
    pwd[2] = (temp_data >> 8) & 0xFF; pwd[3] = temp_data & 0xFF;
    return 1;  // 返回 1 表示成功读取
}

/* ================= 辅助函数:重置界面 ================= */

void Reset_UI(int mode) {
    input_count = 0; // 清空计数
    memset(input_buf, 0, sizeof(input_buf)); // 清空缓冲
    LCD_Clear();   
    if (mode == 1) LCD_Show_String(0, 0, "input your pwd:");
    else if (mode == 2) LCD_Show_String(0, 0, "verify old pwd:");
    else if (mode == 3) LCD_Show_String(0, 0, "input new pwd:");
    LCD_Show_String(1, 0, "                ");
    LCD_Set_Cursor(1, 0);
}

uint8_t Check_Suffix_Password(uint8_t *input, uint8_t count, uint8_t *saved) {
    uint8_t i;
    if (count < PWD_LEN) return 0; 
		// 从输入缓冲区的末尾开始，往前取 PWD_LEN 位进行比对
    // 例如：输入了 7 位 (count=7)，密码 4 位 (PWD_LEN=4)
    // 则比对 input[6], input[5], input[4], input[3] 与 saved[3], saved[2], saved[1], saved[0]
    for (i = 0; i < PWD_LEN; i++) {
        if (input[count - 1 - i] != saved[PWD_LEN - 1 - i]) return 0; 
    }
    return 1; 
}

/* ================= 任务1：按键扫描模块 ================= */
void Task_Key(void *p_arg) {
    int key = 255;
    (void)p_arg;
    
    for (;;) {
        // 1. 扫描所有按键 
        
        key = 255; // 重置
        
        if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_2) == Bit_RESET) {
				OSTimeDly(10);
				if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_2) == Bit_RESET) key = 1; 
				}
        else if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_3) == Bit_RESET) { OSTimeDly(10); if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_3) == Bit_RESET) key = 2; }
        else if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_4) == Bit_RESET) { OSTimeDly(10); if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_4) == Bit_RESET) key = 3; }
        else if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_5) == Bit_RESET) { OSTimeDly(10); if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_5) == Bit_RESET) key = 4; }
        else if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_6) == Bit_RESET) { OSTimeDly(10); if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_6) == Bit_RESET) key = 5; }
        else if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_7) == Bit_RESET) { OSTimeDly(10); if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_7) == Bit_RESET) key = 6; }
        else if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_8) == Bit_RESET) { OSTimeDly(10); if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_8) == Bit_RESET) key = 7; }
        else if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_9) == Bit_RESET) { OSTimeDly(10); if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_9) == Bit_RESET) key = 8; }
        else if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_10) == Bit_RESET) { OSTimeDly(10); if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_10) == Bit_RESET) key = 9; }
        else if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_11) == Bit_RESET) { OSTimeDly(10); if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_11) == Bit_RESET) key = 0; }
        else if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_12) == Bit_RESET) { OSTimeDly(10); if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_12) == Bit_RESET) key = 10; }
        else if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_13) == Bit_RESET) { OSTimeDly(20); if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_13) == Bit_RESET) key = 11; while (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_13) == Bit_RESET);}
        else if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_14) == Bit_RESET) { OSTimeDly(20); if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_14) == Bit_RESET) key = 12; while (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_14) == Bit_RESET);}
        else if (GPIO_ReadInputDataBit(GPIOA, GPIO_Pin_14) == Bit_RESET) { OSTimeDly(20); if (GPIO_ReadInputDataBit(GPIOA, GPIO_Pin_14) == Bit_RESET) key = 13; while (GPIO_ReadInputDataBit(GPIOA, GPIO_Pin_14) == Bit_RESET);}

        // 2. 如果有按键按下，等待松手 
        if (key != 255) {
            // 等待松手，防止阻塞其他任务
            while(GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_2) == Bit_RESET || 
                  GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_3) == Bit_RESET ||
                  GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_4) == Bit_RESET ||
									GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_5) == Bit_RESET ||
									GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_6) == Bit_RESET ||
									GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_7) == Bit_RESET ||
									GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_8) == Bit_RESET ||
									GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_9) == Bit_RESET ||
									GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_10) == Bit_RESET ||
									GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_11) == Bit_RESET ||
									GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_12) == Bit_RESET ) {
                OSTimeDly(20); // 等待松手时让出CPU
            }
            
            // 3. 将键值直接强转为指针发送到消息队列！
            OSQPost(Key_Queue, (void *)key);
        }
        
        // 4. 扫描周期 20ms
        OSTimeDly(20); 
    }
}

/* ================= 任务2：LCD屏幕与逻辑处理模块 ================= */
void Task_LCD(void *p_arg) {
    INT8U err;
    int key_val;
    (void)p_arg;
    INT32U current_tick;
    Reset_UI(1); 

    for (;;) {
        // 1. 阻塞等待按键消息 (没按键时任务休眠，不占CPU)
        key_val = (int)OSQPend(Key_Queue, 0, &err);
        
        if (err == OS_ERR_NONE) {
            
            // 重置密码键 (13)
            if (key_val == 13) {
                current_pwd[0] = 1; current_pwd[1] = 2; current_pwd[2] = 3; current_pwd[3] = 4;
                Save_Password_To_Flash(current_pwd, PWD_LEN);
                LCD_Clear();
                LCD_Show_String(0, 0, "Reset Pwd OK!");
								GPIO_SetBits(GPIOA, GPIO_Pin_15); // 提示音
                OSTimeDly(1500); 
								GPIO_ResetBits(GPIOA, GPIO_Pin_15);
                Reset_UI(1);
                continue; // 跳过后续逻辑
            }

            // 处理系统锁定状态
            if (system_locked) {
                // 锁定状态下忽略所有输入，只响蜂鸣器
                GPIO_SetBits(GPIOA, GPIO_Pin_15); 
                OSTimeDly(5000);//5s
                GPIO_ResetBits(GPIOA, GPIO_Pin_15);   
                continue; 
            }

            // 处理数字键 0~9
            if (key_val >= 0 && key_val <= 9) {
                if (input_count >= MAX_DISP) { 
                    input_count = 0;
                    memset(input_buf, 0, sizeof(input_buf));
                    LCD_Show_String(1, 0, "                "); 
                    LCD_Set_Cursor(1, 0); 
                }
                input_buf[input_count] = key_val;
                input_count++;
                
                // 显示星号并移动光标
                LCD_Write_Data('*'); 
                
                // 实时后缀匹配开锁
                if (sys_mode == 1 && Check_Suffix_Password(input_buf, input_count, current_pwd)) {
                    LCD_Clear();
                    LCD_Show_String(0, 0, "    sucess!    ");
                    error_count = 0; 
                    GPIO_SetBits(GPIOB, GPIO_Pin_15); // 开锁动作
										GPIO_SetBits(GPIOA, GPIO_Pin_15); // 提示音
                    OSTimeDly(1500); 
                    GPIO_ResetBits(GPIOB, GPIO_Pin_15);
										GPIO_ResetBits(GPIOA, GPIO_Pin_15);
                    Reset_UI(1); 
                } 
                else if (sys_mode == 2 && Check_Suffix_Password(input_buf, input_count, current_pwd)) {
                    sys_mode = 3; 
                    Reset_UI(3);  
                }
            } 
            // 处理后退键 (10)
            else if (key_val == 10) {
                if (input_count > 0) {
                    input_count--;
                    input_buf[input_count] = 0; 
                    LCD_Set_Cursor(1, input_count);
                    LCD_Write_Data(' ');
                    LCD_Set_Cursor(1, input_count); // 光标回退
                }
            }
                        // 处理确认键 (11)
            else if (key_val == 11) {
                if (sys_mode == 1) { 
                    current_tick = OSTime; // 获取当前系统 Tick
                    
                    // 如果是第一次输错，或者距离第一次输错已经超过了 2 分钟
                    if (error_count == 0 || (current_tick - first_error_tick) > WINDOW_TIME_TICKS) {
                        error_count = 1;                  // 错误次数重置为 1
                        first_error_tick = current_tick;  // 记录这次错误的时间点
                    } else {
                        error_count++;                    // 在 2 分钟内，错误次数累加
                    }
                    // ================================================================

                    LCD_Clear();
                    LCD_Show_String(0, 0, "  Wrong pwd!  ");
										GPIO_SetBits(GPIOA, GPIO_Pin_15); // 提示音
                    OSTimeDly(1500); 
										GPIO_ResetBits(GPIOA, GPIO_Pin_15);
                    
                    if (error_count >= 3) {
                        LCD_Clear();
                        LCD_Show_String(0, 0, "Too many err! ");
                        LCD_Show_String(1, 0, "Locked 2 Mins!"); 
                        system_locked = 1;
                        lock_start_time = current_tick; // 记录锁定开始时间
                        
                        GPIO_SetBits(GPIOA, GPIO_Pin_15);  // 提示音
                        OSTimeDly(3000); // 报警3s
                        GPIO_ResetBits(GPIOA, GPIO_Pin_15);
                    }
										if (!system_locked) Reset_UI(1);
                }else if(sys_mode ==2){
									  LCD_Clear();
										LCD_Show_String(0, 0, "Old pwd wrong!");
										GPIO_SetBits(GPIOA, GPIO_Pin_15); // 提示音
										OSTimeDly(150);
										GPIO_ResetBits(GPIOA, GPIO_Pin_15);
										sys_mode = 1; 
										Reset_UI(1);
								
								}else if(sys_mode ==3) {
									if (input_count >= PWD_LEN) { 
                for (int i = 0; i < PWD_LEN; i++) {
                    // 取输入缓冲区的最后 4 位保存
                    current_pwd[i] = input_buf[input_count - PWD_LEN + i]; 
                }
								Save_Password_To_Flash(current_pwd, PWD_LEN);
                LCD_Clear();
                LCD_Show_String(0, 0, "Pwd changed OK!");
								GPIO_SetBits(GPIOA, GPIO_Pin_15); // 提示音
                OSTimeDly(150);
								GPIO_ResetBits(GPIOA, GPIO_Pin_15);
                sys_mode = 1; // 修改成功，退回开锁模式
                Reset_UI(1);  // 重置界面，用户立刻可以用新密码测试开锁！
								}else{
								  LCD_Clear();
									LCD_Show_String(0, 0, "Too low!");
									OSTimeDly(150);
									Reset_UI(3); 
								}
							}
						}
            // 处理修改密码键 (12)
            else if (key_val == 12) {
							if(sys_mode==1){
                sys_mode = 2; 
                Reset_UI(2);
								OSTimeDly(10);
							}else if(sys_mode==2){
								sys_mode = 1; 
                    Reset_UI(1); 
								OSTimeDly(10);
							}
            
        }
			}
        
        // 3. 检查 2 分钟锁定是否到期
        if (system_locked) {
            // 使用 OSTime 计算时间差
            if ((OSTime - lock_start_time) >= LOCK_TIME_TICKS) {
                system_locked = 0;
                error_count = 0; 
								first_error_tick = 0; // 清空第一次错误的时间记录
                LCD_Clear();
                LCD_Show_String(0, 0, "Unlock OK!    "); 
                OSTimeDly(1500);
                Reset_UI(1);   
            }
        }
        
        // 任务循环周期
        OSTimeDly(1); 
    }
}
		

/* ================= 主函数 ================= */
int main(void) {
		NVIC_PriorityGroupConfig(NVIC_PriorityGroup_2); //设置NVIC中断分组2
    SystemInit();       
    GPIO_Configuration();    
    LCD_Init();         
    USART1_IR_Sim_Init(); 
    // 读取 Flash 密码
    if(!Load_Password_From_Flash(current_pwd, PWD_LEN)) {
        current_pwd[0] = 1; current_pwd[1] = 2; current_pwd[2] = 3; current_pwd[3] = 4;
    }
		if (SysTick_Config(SystemCoreClock / 1000)) { 
    // 如果配置失败，死循环
    while (1); 
		}
    // 初始化 uC/OS-II
    OSInit(); 
    
    // 创建消息队列
    Key_Queue = OSQCreate(&Key_Queue_Msg[0], KEY_QUEUE_SIZE);
    
    // 创建任务
    OSTaskCreate(Task_Key, (void *)0, &Task_Key_Stk[TASK_KEY_STK_SIZE-1], TASK_KEY_PRIO);
    OSTaskCreate(Task_LCD, (void *)0, &Task_LCD_Stk[TASK_LCD_STK_SIZE-1], TASK_LCD_PRIO);
    
    // 启动多任务调度 (此函数不会返回)
    OSStart(); 
    
    return 0;
}
