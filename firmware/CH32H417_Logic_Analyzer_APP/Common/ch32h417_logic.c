/********************************** (C) COPYRIGHT  *******************************
 * File Name          : ch32h417_logic.c
 * Author             : Q2H2
 * Version            : V1.0.0
 * Date               : 2026/05/18
 * Description        : Core logic analyzer firmware functions for CH32H417, 
 *                      including clock configuration and HSADC handling.
 ********************************************************************************/
#include <string.h>
#include "ch32h417_logic.h"
#include "ch32h417_it.h"
#include "ch32h417_uhsif.h"
#include "ch32h417_usb.h"
#include "ch32h417_usbss_device.h"
#include "usb_desc.h"

uint8_t adc_flag = 0;
volatile uint32_t Flash_Erase_Page_Size = Size_8KB;
LOGIC_ADC_PARA logic_adc_info;
__attribute__((aligned(32))) uint16_t ADC_BufA[ADC_BUF_LEN + 1024];    // HADC double buffer 1
__attribute__((aligned(32))) uint16_t ADC_BufB[ADC_BUF_LEN + 1024];    // HADC double buffer 2

/* ------------------------------------------------------------------------
 * HSADC dual-buffer hand-off queue (producer: HSADC_IRQHandler, consumer:
 * LOGIC_ADC_Main_Process).
 *
 * Selecting the upload buffer from "usb_endp3_up_count & 1" assumes the 1:1
 * alternation between ADC_BufA / ADC_BufB can never be broken. Once the reader
 * falls behind (adc_over: both buffers are full and the ISR has already
 * re-armed them) that assumption silently breaks and the main loop can upload
 * a buffer that the DMA is currently filling (torn data) or repeat the same
 * buffer twice.
 *
 * The ISR now records the index of the buffer it has just completed, in
 * completion order, into a 2-deep queue; the main loop only ever uploads the
 * index it pops. Producer/consumer cursors are free running and compared
 * modulo the queue depth, so no wrap-around ambiguity exists.
 * ------------------------------------------------------------------------ */
static volatile uint8_t adc_buf_queue[2] = { 0, 0 };    /* 0 = ADC_BufA, 1 = ADC_BufB */
static volatile uint8_t adc_buf_wr = 0;                 /* ISR write cursor      */
static volatile uint8_t adc_buf_rd = 0;                 /* main-loop read cursor */
static volatile uint8_t adc_buf_overflow = 0;           /* dropped frames (reader too slow) */

/* 2-slot non-blocking EP1 IN TX queue (32B per slot, matching host PACKET_SIZE_IN) */
static uint8_t ep1_tx_queue[2][32];
static volatile uint8_t ep1_tx_wr = 0;
static volatile uint8_t ep1_tx_rd = 0;

void HSADC_IRQHandler(void) __attribute__((interrupt("WCH-Interrupt-fast")));

/*********************************************************************
 * @fn      UHSIF_Clock_Set
 *
 * @brief   Initializes Logic sys PLL & sys CLK.
 * @param   rcc_pll  See Bit definition for RCC_PLLCFGR register
 * @return  none
 */
void UHSIF_Clock_Set(uint32_t rcc_pll)
{
    RCC->CFGR0 = (RCC->CFGR0 & ~RCC_SW) | RCC_SW_HSI;
    while((RCC->CFGR0 & RCC_SWS) != RCC_SWS_HSI);    // Wait for clock to stabilize

    RCC->PLLCFGR &= ~0x80000000u;
    RCC->CTLR &= ~RCC_PLLON;

    RCC->PLLCFGR &= (uint32_t)((uint32_t)~(RCC_PLLMUL));
    RCC->PLLCFGR |= (uint32_t)rcc_pll;
    RCC->PLLCFGR &= (uint32_t)((uint32_t)~(RCC_PLL_SRC_DIV));
    RCC->PLLCFGR |= (uint32_t)RCC_PLL_SRC_DIV1;
    RCC->PLLCFGR &= (uint32_t)((uint32_t)~(RCC_PLLSRC));
    RCC->PLLCFGR |= (uint32_t)RCC_PLLSRC_HSE;

    RCC->CTLR |= RCC_PLLON;
    while((RCC->CTLR & RCC_PLLRDY) == 0);
    RCC->PLLCFGR |= 0x80000000u;

    RCC->CFGR0 = (RCC->CFGR0 & ~RCC_SW) | RCC_SW_PLL;    // Switch to PLL clock, wait for clock to stabilize
    while((RCC->CFGR0 & RCC_SWS) != RCC_SWS_PLL);
    SystemAndCoreClockUpdate();
    USART_Printf_Init(921600);    // Reinit baud rate
    Delay_Ms(100);                // Need delay time
}

/*********************************************************************
 * @fn      Set_Logic_Para_Fun
 *
 * @brief   Initializes Logic sys collection.
 *
 * @return  none
 */
void Set_Logic_Para_Fun(uint8_t logic_bit, uint8_t logic_sys)
{
    uint8_t uhsif_div;
    uint32_t rcc_pll;

    /* Stop the acquisition BEFORE touching the PLL / divider. UHSIF_Clock_Set()
       reprograms the PLL and then blocks in Delay_Ms(100); if UHSIF were still
       running during that window it would keep filling the 256 KB buffer while
       the main loop is stalled, guaranteeing an immediate logic_over. */
    UHSIF_Start(DISABLE);

    switch(logic_sys)
    {
    case 0x00:    // 200M  400/2
        rcc_pll = RCC_PLLMUL16;
        uhsif_div = RCC_UHSIFDIV_DIV2;
        break;
    case 0x01:    // 187M 25*15/2 =187.5
        rcc_pll = RCC_PLLMUL15;
        uhsif_div = RCC_UHSIFDIV_DIV2;
        break;
    case 0x02:    // 175  25*14/2 = 175
        rcc_pll = RCC_PLLMUL14;
        uhsif_div = RCC_UHSIFDIV_DIV2;
        break;
    case 0x03:    // 162M 25*13/2 = 162.5
        rcc_pll = RCC_PLLMUL13;
        uhsif_div = RCC_UHSIFDIV_DIV2;
        break;
    case 0x04:    // 156M  25*12.5/2 = 156.25
        rcc_pll = RCC_PLLMUL12_5;
        uhsif_div = RCC_UHSIFDIV_DIV2;
        break;
    case 0x05:    // 25*12/2 = 150
        rcc_pll = RCC_PLLMUL12;
        uhsif_div = RCC_UHSIFDIV_DIV2;
        break;
    case 0x06:    // 25*11/2 = 137.5
        rcc_pll = RCC_PLLMUL11;
        uhsif_div = RCC_UHSIFDIV_DIV2;
        break;
    case 0x07:    // 25*10/2 = 125
        rcc_pll = RCC_PLLMUL10;
        uhsif_div = RCC_UHSIFDIV_DIV2;
        break;
    case 0x08:    // 25*9/2 = 112.5
        rcc_pll = RCC_PLLMUL9;
        uhsif_div = RCC_UHSIFDIV_DIV2;
        break;
    case 0x09:    // 100
        rcc_pll = RCC_PLLMUL16;
        uhsif_div = RCC_UHSIFDIV_DIV4;
        break;
    case 0x0a:    // 187.5 /2 =
        rcc_pll = RCC_PLLMUL15;
        uhsif_div = RCC_UHSIFDIV_DIV4;
        break;
    case 0x0b:    // 25*14/2 = 175/2 = 87.5
        rcc_pll = RCC_PLLMUL14;
        uhsif_div = RCC_UHSIFDIV_DIV4;
        break;
    case 0x0c:    // 162.5/2 = 81.5
        rcc_pll = RCC_PLLMUL13;
        uhsif_div = RCC_UHSIFDIV_DIV4;
        break;
    case 0x0d:    // 156.25/2 = 78.125
        rcc_pll = RCC_PLLMUL12_5;
        uhsif_div = RCC_UHSIFDIV_DIV4;
        break;
    case 0x0e:    // 150/2 = 75
        rcc_pll = RCC_PLLMUL12;
        uhsif_div = RCC_UHSIFDIV_DIV4;
        break;
    case 0x0f:    // 137.5/2 = 68.75
        rcc_pll = RCC_PLLMUL11;
        uhsif_div = RCC_UHSIFDIV_DIV4;
        break;
    case 0x10:      //400/8 = 50
        rcc_pll = RCC_PLLMUL16;
        uhsif_div = RCC_UHSIFDIV_DIV8;        
        break;
    case 0x11:      //400/10 = 40
        rcc_pll = RCC_PLLMUL16;
        uhsif_div = RCC_UHSIFDIV_DIV10;  
        break;
    case 0x12:      //400/16 = 25
        rcc_pll = RCC_PLLMUL16;
        uhsif_div = RCC_UHSIFDIV_DIV16;      
        break;
    case 0x13:      //400/20 = 20
        rcc_pll = RCC_PLLMUL16;
        uhsif_div = RCC_UHSIFDIV_DIV20;      
        break;   
    case 0x14:      //400/25 = 16
        rcc_pll = RCC_PLLMUL16;
        uhsif_div = RCC_UHSIFDIV_DIV25;          
        break;  
    case 0x15:      //400/32 = 12.5
        rcc_pll = RCC_PLLMUL16;
        uhsif_div = RCC_UHSIFDIV_DIV32;       
        break;
    case 0x16:      //400/40 = 10
        rcc_pll = RCC_PLLMUL16;
        uhsif_div = RCC_UHSIFDIV_DIV40; 
        break;
    case 0x17:      //400/50 = 8
        rcc_pll = RCC_PLLMUL16;
        uhsif_div = RCC_UHSIFDIV_DIV50; 
        break;
    case 0x18:      //400/64 = 6.25
        rcc_pll = RCC_PLLMUL16;
        uhsif_div = RCC_UHSIFDIV_DIV64; 
        break;        
    default:    // Default 100M
        rcc_pll = RCC_PLLMUL16;
        uhsif_div = RCC_UHSIFDIV_DIV4;
        break;
    }
    logic_adc_info.uhsif_div = uhsif_div;
    if(logic_adc_info.usb_status == USB_U2_CONNECT)
    {    // USB2.0 high speed, reconfigure buffer descriptor
        if(logic_bit == 8)
        {
            rcc_pll = RCC_PLLMUL16;                 // Default 400M
            uhsif_div = RCC_UHSIFDIV_DIV10;         // 10x divider, speed 40MB
            logic_adc_info.logic_sys = 0x11;        // 40MHz index (NEW-08)
        }
        else if(logic_bit == 16)
        {
            rcc_pll = RCC_PLLMUL16;                 // Default 400M
            uhsif_div = RCC_UHSIFDIV_DIV20;         // 20x divider, speed 20MB
            logic_adc_info.logic_sys = 0x13;        // 20MHz index (NEW-08)
        }
        logic_adc_info.uhsif_div = uhsif_div;
        UHSIF_Clock_Set(rcc_pll);                   // Configure system PLL clock
        UHSIF_Set_Para(logic_bit, uhsif_div);       // Configure parallel acquisition parameters
    }
    else
    {                                               // USB3.0 super speed
        UHSIF_Clock_Set(rcc_pll);                   // Configure system PLL clock
        UHSIF_Set_Para(logic_bit, uhsif_div);       // Configure parallel acquisition parameters
    }
}

/*********************************************************************
 * @fn      Dac_Init
 *
 * @brief   Initializes dac collection.
 *
 * @return  none
 */
void Dac_Init(void)
{
    GPIO_InitTypeDef GPIO_InitStructure = { 0 };
    DAC_InitTypeDef DAC_InitType = { 0 };

    RCC_HB2PeriphClockCmd(RCC_HB2Periph_GPIOA, ENABLE);
    RCC_HB1PeriphClockCmd(RCC_HB1Periph_DAC, ENABLE);

    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_5;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_AIN;
    GPIO_Init(GPIOA, &GPIO_InitStructure);

    DAC_InitType.DAC_Trigger = DAC_Trigger_None;
    DAC_InitType.DAC_WaveGeneration = DAC_WaveGeneration_None;
    DAC_InitType.DAC_LFSRUnmask_TriangleAmplitude = DAC_LFSRUnmask_Bit0;
    DAC_InitType.DAC_OutputBuffer = DAC_OutputBuffer_Enable;
    DAC_Init(DAC_Channel_2, &DAC_InitType);
    DAC_Cmd(DAC_Channel_2, ENABLE);
    DAC_SetChannel2Data(DAC_Align_12b_R, 34);    // Default output 0, voltage 3.3V (WEU6: PA5 / VIOH_SET / DAC2)
}

/*********************************************************************
 * @fn      DAC_OUT
 *
 * @brief    dac out data.
 *
 * @return  none
 */
void DAC_OUT(uint16_t dac_value)
{
    DAC_SetChannel2Data(DAC_Align_12b_R, dac_value);                            /* WEU6: DAC2 on PA5 */
}

/*********************************************************************
 * @fn      HSADC_Function_Init
 *
 * @brief   Initializes HSADC collection.
 * @return  none
 */
void HSADC_Function_Init(void)
{
    HSADC_InitTypeDef HSADC_InitStructure = { 0 };
    GPIO_InitTypeDef GPIO_InitStructure = { 0 };
    if(logic_adc_info.adc_channel == ADC_CHANNEL0)
    {
        GPIO_InitStructure.GPIO_Pin = GPIO_Pin_2;                               /* WEU6: L_ADC0 = PC2 */
        GPIO_InitStructure.GPIO_Mode = GPIO_Mode_AIN;
        GPIO_Init(GPIOC, &GPIO_InitStructure);
    }
    else if(logic_adc_info.adc_channel == ADC_CHANNEL1)
    {
        GPIO_InitStructure.GPIO_Pin = GPIO_Pin_3;                               /* WEU6: L_ADC1 = PC3 */
        GPIO_InitStructure.GPIO_Mode = GPIO_Mode_AIN;
        GPIO_Init(GPIOC, &GPIO_InitStructure);
    }
    HSADC_InitStructure.HSADC_BurstMode = ENABLE;
        if(logic_adc_info.adc_bit == ADC_GET_WIDTH8)
    {
        HSADC_InitStructure.HSADC_DMA_TransferLen = ADC_BUF_LEN - 1;                // 1024*16-1; // 16K per acquisition
    }
    else if(logic_adc_info.adc_bit == ADC_GET_WIDTH10)
    {
        HSADC_InitStructure.HSADC_DMA_TransferLen = ADC_BUF_LEN/2 - 1;              // 1024*16-1; // 16K per acquisition
    }
    HSADC_InitStructure.HSADC_BurstMode_TransferLen = 3;
    HSADC_InitStructure.HSADC_BurstMode_DMA_LastTransferLen = 16;

    HSADC_InitStructure.HSADC_ClockDivision = logic_adc_info.adc_div;           // ADC divider: 400/(adc_div+1)/5 = adc sys
    HSADC_InitStructure.HSADC_DMA = ENABLE;
    HSADC_InitStructure.HSADC_RxAddress0 = (uint32_t)ADC_BufA;
    HSADC_InitStructure.HSADC_RxAddress1 = (uint32_t)ADC_BufB;

    HSADC_InitStructure.HSADC_DualBuffer = ENABLE;
    HSADC_InitStructure.HSADC_FirstConversionCycle = HSADC_First_Conversion_Cycle_8;
    if(logic_adc_info.adc_bit == ADC_GET_WIDTH8)
    {
        HSADC_InitStructure.HSADC_DataSize = HSADC_DataSize_8b;
    }
    else if(logic_adc_info.adc_bit == ADC_GET_WIDTH10)
    {
        HSADC_InitStructure.HSADC_DataSize = HSADC_DataSize_16b;
    }
    HSADC_Init(&HSADC_InitStructure);
    if(logic_adc_info.adc_channel == ADC_CHANNEL0)
    {
        HSADC_ChannelConfig(HSADC_Channel_2);                                   /* WEU6: PC2 = HSADC2 */
    }
    else if(logic_adc_info.adc_channel == ADC_CHANNEL1)
    {
        HSADC_ChannelConfig(HSADC_Channel_3);                                   /* WEU6: PC3 = HSADC3 */
    }
    /* A previous CMD_SET_ADC_STOP may have left a completed frame in the queue
       (wr != rd). Re-arm the queue before the DMA / IRQ is allowed to post again. */
    adc_buf_wr = 0;
    adc_buf_rd = 0;
    adc_buf_overflow = 0;
    NVIC_SetPriority(HSADC_IRQn, V5F_IRQ_PRIO(1, 0));
    NVIC_EnableIRQ(HSADC_IRQn);
    HSADC_ITConfig(HSADC_IT_DMAEnd, ENABLE);
    logic_adc_info.usb30_endp3_up = USB_SUCESEE_FLAG;
    logic_adc_info.usb20_endp3_up = USB_SUCESEE_FLAG;
    logic_adc_info.adc_rec_total = 0;
    logic_adc_info.adc_flag = 0;
    logic_adc_info.usb_endp3_up_count = 0;
}

/*********************************************************************
 * @fn      HSADC_Function_Start
 *
 * @brief   Starts HSADC acquisition, reconfiguring system PLL and enabling conversion.
 *
 * @return  none
 */
void HSADC_Function_Start(void)
{
    /* WEU6: VIOH_SET is driven by DAC2 (PA5); force the threshold back to the
       3.3V safe level before UHSIF_Clock_Set() reprograms the PLL. */
    DAC_SetChannel2Data(DAC_Align_12b_R, 34);
    Delay_Ms(10);
    UHSIF_Clock_Set(RCC_PLLMUL16);    // Configure system PLL clock, 400M system clock 26-05-09
    HSADC_Function_Init();
    HSADC_Cmd(ENABLE);
    HSADC_SoftwareStartConvCmd(ENABLE);
}

/*********************************************************************
 * @fn      HSADC_Function_Stop
 *
 * @brief   Stops HSADC acquisition, disables interrupts, and resets the HSADC peripheral.
 *
 * @return  none
 */
void HSADC_Function_Stop(void)
{
    HSADC_Cmd(DISABLE);
    NVIC_DisableIRQ(HSADC_IRQn);
    /* Clear in-flight EP3 hardware DMA chain ONLY when actively streaming (do not touch EP3 when idle) */
    if(logic_adc_info.usb_trans_flag == ENABLE)
    {
        if(logic_adc_info.usb_status == USB_U3_CONNECT)
        {
            USBSSD->EP3_TX.UEP_TX_CR = USBSS_EP_TX_CHAIN_CLR;
        }
        else if(logic_adc_info.usb_status == USB_U2_CONNECT)
        {
            USBHSD->UEP3_TX_CTRL = (USBHSD->UEP3_TX_CTRL & ~USBHS_UEP_T_RES_MASK) | USBHS_UEP_T_RES_NAK;
            USBHSD->UEP3_TX_LEN = 0;
        }
    }
    logic_adc_info.usb30_endp3_up = USB_SUCESEE_FLAG;
    logic_adc_info.usb20_endp3_up = USB_SUCESEE_FLAG;
    logic_adc_info.adc_rec_total = 0;
    logic_adc_info.adc_flag = 0;
    /* Drop any frame that was completed but not yet uploaded, so the next
       CMD_SET_ADC_START always begins from a clean, empty queue. */
    adc_buf_wr = 0;
    adc_buf_rd = 0;
    adc_buf_overflow = 0;
    HSADC->STATR = 0x07;
    RCC_HB2PeriphResetCmd(RCC_HB2Periph_HSADC, ENABLE);
    Delay_Ms(10);
    RCC_HB2PeriphResetCmd(RCC_HB2Periph_HSADC, DISABLE);
    DAC_OUT(logic_adc_info.logic_level);                                        /* WEU6: restore VIOH_SET threshold after ADC stop */
}

/*********************************************************************
 * @fn      LOGIC_Para_Init
 *
 * @brief   Initializes logic analyzer parameters to default values.
 *
 * @return  none
 */
void LOGIC_Para_Init(void)
{
    GPIO_InitTypeDef  GPIO_InitStructure;
    RCC_HB2PeriphClockCmd(RCC_HB2Periph_GPIOB,ENABLE);
    logic_adc_info.usb_status = USB_NO_CONNECT;
    logic_adc_info.usb30_endp1_down = USB_SUCESEE_FLAG;
    logic_adc_info.usb20_endp1_down = USB_SUCESEE_FLAG;
    logic_adc_info.usb30_endp1_up = USB_SUCESEE_FLAG;
    logic_adc_info.usb20_endp1_up = USB_SUCESEE_FLAG;
    ep1_tx_wr = 0;
    ep1_tx_rd = 0;
    /* Safe legal defaults so CMD_SET_START / CMD_SET_ADC_START never run with 0 width/div (B10/B13) */
    logic_adc_info.logic_bit = 0x10;
    logic_adc_info.logic_sys = 0x09;                                            /* 100 MHz */
    logic_adc_info.uhsif_div = RCC_UHSIFDIV_DIV4;
    logic_adc_info.logic_level = LOGIC_DAC_DEFAULT;                             /* 34 (~3.32V) */
    logic_adc_info.adc_bit = ADC_GET_WIDTH10;
    logic_adc_info.adc_div = 3;                                                 /* 20 MHz */
    logic_adc_info.adc_channel = ADC_CHANNEL0;
    logic_adc_info.adc_flag = 0;
    logic_adc_info.usb_ram_over_flag = 0;
    logic_adc_info.last_overflow_type = 0;
    logic_adc_info.logic_overflow_count = 0;
    logic_adc_info.adc_overflow_count = 0;
    logic_adc_info.iap_jump_flag = 0;
    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_0 | GPIO_Pin_1;      //usb link && usb trans (WEU6: PB0=LED1, PB1=LED2)
    GPIO_InitStructure.GPIO_Speed = GPIO_Speed_Very_High;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_Out_PP;              
    GPIO_Init(GPIOB, &GPIO_InitStructure);
    logic_adc_info.usb_trans_count = 0;
    logic_adc_info.usb_trans_flag = 0;
    USB_RUN_ON( );
    USB_LINK_OFF( );
}

static void LOGIC_EP1_Tx_Reset(void)
{
    ep1_tx_wr = 0;
    ep1_tx_rd = 0;
    logic_adc_info.usb30_endp1_up = USB_SUCESEE_FLAG;
    logic_adc_info.usb20_endp1_up = USB_SUCESEE_FLAG;
    ep1_tx_wr = 0;
    ep1_tx_rd = 0;
}

static void LOGIC_EP1_Tx_Poll(void)
{
    if((uint8_t)(ep1_tx_wr - ep1_tx_rd) == 0u)
    {
        return;
    }

    if(logic_adc_info.usb_status == USB_U3_CONNECT)
    {
        if(logic_adc_info.usb30_endp1_up != USB_SUCESEE_FLAG)
        {
            return;
        }
        memcpy(USBSS_EP1_Tx_Buf, ep1_tx_queue[ep1_tx_rd & 0x01u], 32);
        ep1_tx_rd++;
        logic_adc_info.usb30_endp1_up = USB_BUSY_FLAG;
        USBSSD->EP1_TX.UEP_TX_DMA = (uint32_t)USBSS_EP1_Tx_Buf;
        USBSSD->EP1_TX.UEP_TX_CHAIN_LEN = 32;
        USBSSD->EP1_TX.UEP_TX_CHAIN_EXP_NUMP = 1;
    }
    else if(logic_adc_info.usb_status == USB_U2_CONNECT)
    {
        if(logic_adc_info.usb20_endp1_up != USB_SUCESEE_FLAG)
        {
            return;
        }
        memcpy(USBSS_EP1_Tx_Buf, ep1_tx_queue[ep1_tx_rd & 0x01u], 32);
        ep1_tx_rd++;
        logic_adc_info.usb20_endp1_up = USB_BUSY_FLAG;
        USBHSD->UEP1_TX_DMA = (uint32_t)USBSS_EP1_Tx_Buf;
        USBHSD->UEP1_TX_LEN = 32;
        USBHSD->UEP1_TX_CTRL = (USBHSD->UEP1_TX_CTRL & ~USBHS_UEP_T_RES_MASK) | USBHS_UEP_T_RES_ACK;
    }
}

static uint8_t LOGIC_EP1_Tx_Enqueue(const SENDLOGIC_PARA *pkt)
{
    LOGIC_EP1_Tx_Poll();
    if((uint8_t)(ep1_tx_wr - ep1_tx_rd) >= 2u)
    {
        return 0;
    }
    uint8_t slot = ep1_tx_wr & 0x01u;
    memset(ep1_tx_queue[slot], 0x00, 32);
    memcpy(ep1_tx_queue[slot], pkt, sizeof(SENDLOGIC_PARA));
    ep1_tx_wr++;
    LOGIC_EP1_Tx_Poll();
    return 1;
}

static void LOGIC_EP1_Rx_Rearm(uint8_t is_u3, uint8_t is_u2)
{
    if(is_u3 && (logic_adc_info.usb_status == USB_U3_CONNECT))
    {
        USBSSD->EP1_RX.UEP_RX_DMA = (uint32_t)&USBSS_EP1_Rx_Buf;
        USBSSD->EP1_RX.UEP_RX_CHAIN_MAX_NUMP = 1;
    }
    if(is_u2 && (logic_adc_info.usb_status == USB_U2_CONNECT))
    {
        USBHSD->UEP1_RX_CTRL = (USBHSD->UEP1_RX_CTRL & ~USBHS_UEP_R_RES_MASK) | USBHS_UEP_R_RES_ACK;
    }
}

/*********************************************************************
 * @fn      LOGIC_ADC_CMD_Process
 *
 * @brief   Initializes Logic&adc collection.
 *
 * @return  none
 */
void LOGIC_ADC_CMD_Process(void)
{
    uint8_t len = 0;
    uint8_t is_u3;
    uint8_t is_u2;
    LOGIC_PARA cmd_local;
    SENDLOGIC_PARA resp_local;

    /* Always drain queued EP1 IN packets (e.g., 0xBC/0xBF queued behind 0xBD) */
    LOGIC_EP1_Tx_Poll();

    is_u3 = logic_adc_info.usb30_endp1_down;
    is_u2 = logic_adc_info.usb20_endp1_down;

    if((is_u2 == 0x00) && (is_u3 == 0x00))
    {
        return;
    }
    /* Copy received command into local buffer before clearing flag / executing (B06) */
    memcpy(&cmd_local, (const void *)pLogic_Para, sizeof(LOGIC_PARA));
    memset(&resp_local, 0x00, sizeof(SENDLOGIC_PARA));
    logic_adc_info.usb20_endp1_down = 0x00;
    logic_adc_info.usb30_endp1_down = 0x00;

    switch(cmd_local.Logic_Cmd)
    {
        /* Logic commands */
    case CMD_SET_LOGIC_PARA: /* Set acquisition parameters */
        logic_adc_info.logic_bit = cmd_local.Logic_Buf[0];
        logic_adc_info.logic_sys = cmd_local.Logic_Buf[1];
        Set_Logic_Para_Fun(logic_adc_info.logic_bit, logic_adc_info.logic_sys);
        resp_local.Logic_Cmd = CMD_SET_LOGIC_PARA | CMD_RETURN_PARA;
        resp_local.Logic_Len = 1;
        resp_local.Logic_Status = 0x00;
        len = 3;
        break;
    case CMD_SET_LOGIC_LEVEL: /* Set acquisition level (clamped to safe [33, 751] for WEU6 U8) */
    {
        uint16_t raw_lvl = ((uint16_t)cmd_local.Logic_Buf[0] << 8) | cmd_local.Logic_Buf[1];
        if(raw_lvl < LOGIC_DAC_MIN)
            raw_lvl = LOGIC_DAC_MIN;
        else if(raw_lvl > LOGIC_DAC_MAX)
            raw_lvl = LOGIC_DAC_MAX;
        logic_adc_info.logic_level = raw_lvl;
        DAC_OUT(logic_adc_info.logic_level);                                    // Set DAC output voltage, configure DAC first
        resp_local.Logic_Cmd = CMD_SET_LOGIC_LEVEL | CMD_RETURN_PARA;
        resp_local.Logic_Len = 1;
        resp_local.Logic_Status = 0x00;
        len = 3;
        break;
    }
    case CMD_SET_START: /* Start acquisition */
        UHSIF_Set_Para(logic_adc_info.logic_bit, logic_adc_info.uhsif_div);     // Configure parallel acquisition parameters
        logic_adc_info.usb_ram_over_flag = 0;
        logic_adc_info.last_overflow_type = 0;
        logic_adc_info.logic_overflow_count = 0;
        logic_adc_info.adc_overflow_count = 0;
        logic_adc_info.usb_trans_flag = ENABLE;
        logic_adc_info.usb_trans_count = 0;
        NVIC_EnableIRQ(UHSIF_IRQn);                                             // Explicitly re-enable UHSIF IRQ (P1-4)
        UHSIF_Start(ENABLE);                     // Start data acquisition
        len = 0;
        break;
    case CMD_SET_STOP: /* Stop acquisition (no response for PulseView compatibility; keep overflow stats for 0xAF) */
        NVIC_DisableIRQ(UHSIF_IRQn);
        UHSIF_Start(DISABLE);                                                   // Stop data acquisition
        if(logic_adc_info.usb_trans_flag == ENABLE)
        {
            if(logic_adc_info.usb_status == USB_U3_CONNECT)
            {
                /* Clear in-flight DMA chain ONLY when actively streaming; do not disturb idle EP2 */
                USBSSD->EP2_TX.UEP_TX_CR = USBSS_EP_TX_CHAIN_CLR;
            }
            else if(logic_adc_info.usb_status == USB_U2_CONNECT)
            {
                USBHSD->UEP2_TX_CTRL = (USBHSD->UEP2_TX_CTRL & ~USBHS_UEP_T_RES_MASK) | USBHS_UEP_T_RES_NAK;
                USBHSD->UEP2_TX_LEN = 0;
            }
        }
        UHSIF_Para_Init();
        logic_adc_info.usb_trans_flag = DISABLE;
        logic_adc_info.usb_trans_count = 0;
        USB_LINK_ON();
        /* Keep usb_ram_over_flag latched until next CMD_SET_START / CMD_SET_ADC_START,
         * so preserved logic_overflow_count (for 0xAF) does not re-emit 0xBD on repeated 0xA3. */
        len = 0;
        break;
    case CMD_GET_LOGIC_PARA: /* Get acquisition parameters */
        resp_local.Logic_Cmd = CMD_GET_LOGIC_PARA | CMD_RETURN_PARA;
        resp_local.Logic_Len = 3;
        resp_local.Logic_Status = 0x00;
        resp_local.Logic_Buf[0] = logic_adc_info.logic_bit;
        resp_local.Logic_Buf[1] = logic_adc_info.logic_sys;
        len = 5;
        break;
    case CMD_GET_LOGIC_LEVEL: /* Get acquisition level */
        resp_local.Logic_Cmd = CMD_GET_LOGIC_LEVEL | CMD_RETURN_PARA;
        resp_local.Logic_Len = 3;
        resp_local.Logic_Status = 0x00;
        resp_local.Logic_Buf[0] = (uint8_t)(logic_adc_info.logic_level >> 8);
        resp_local.Logic_Buf[1] = (uint8_t)(logic_adc_info.logic_level);
        len = 5;
        break;

        /* ADC commands */
    case CMD_SET_ADC_PARA: /* Set ADC acquisition parameters */
        logic_adc_info.adc_bit = cmd_local.Logic_Buf[0];
        logic_adc_info.adc_div = cmd_local.Logic_Buf[1];
        resp_local.Logic_Cmd = CMD_SET_ADC_PARA | CMD_RETURN_PARA;
        resp_local.Logic_Len = 1;
        resp_local.Logic_Status = 0x00;
        len = 3;
        break;
    case CMD_SET_ADC_CHANNEL: /* Set ADC acquisition channel */
        logic_adc_info.adc_channel = cmd_local.Logic_Buf[0];
        resp_local.Logic_Cmd = CMD_SET_ADC_CHANNEL | CMD_RETURN_PARA;
        resp_local.Logic_Len = 1;
        resp_local.Logic_Status = 0x00;
        len = 3;
        break;
    case CMD_SET_ADC_START: /* Start ADC acquisition */
        logic_adc_info.usb_ram_over_flag = 0;
        logic_adc_info.last_overflow_type = 0;
        logic_adc_info.logic_overflow_count = 0;
        logic_adc_info.adc_overflow_count = 0;
        logic_adc_info.usb_trans_flag = ENABLE;
        logic_adc_info.usb_trans_count = 0;
        HSADC_Function_Start();
        len = 0;
        break;
    case CMD_SET_ADC_STOP: /* Stop ADC acquisition (no response; keep overflow stats for 0xAF) */
        /* Keep usb_ram_over_flag latched until next CMD_SET_ADC_START / CMD_SET_START,
         * so preserved adc_overflow_count (for 0xAF) does not re-emit 0xBD on repeated 0xA9. */
        HSADC_Function_Stop();
        logic_adc_info.usb_trans_flag = DISABLE;
        logic_adc_info.usb_trans_count = 0;
        USB_LINK_ON();
        len = 0;
        break;
    case CMD_GET_ADC_PARA: /* Get ADC acquisition parameters */
        resp_local.Logic_Cmd = CMD_GET_ADC_PARA | CMD_RETURN_PARA;
        resp_local.Logic_Len = 3;
        resp_local.Logic_Status = 0x00;
        resp_local.Logic_Buf[0] = logic_adc_info.adc_bit;
        resp_local.Logic_Buf[1] = logic_adc_info.adc_div;
        len = 5;
        break;
    case CMD_GET_ADC_CHANNEL: /* Get ADC acquisition channel */
        resp_local.Logic_Cmd = CMD_GET_ADC_CHANNEL | CMD_RETURN_PARA;
        resp_local.Logic_Len = 2;
        resp_local.Logic_Status = 0x00;
        resp_local.Logic_Buf[0] = logic_adc_info.adc_channel;
        len = 4;
        break;
    case CMD_GET_VERSION: /* Get version */
        resp_local.Logic_Cmd = CMD_GET_VERSION | CMD_RETURN_PARA;
        resp_local.Logic_Len = 3;
        resp_local.Logic_Status = 0x00;
        resp_local.Logic_Buf[0] = SOFTWARE_VERSION;                             /* Software version */
        resp_local.Logic_Buf[1] = HARDWARE_VERSION;                             /* Hardware version */
        len = 5;
        break;
    case CMD_GET_CAPTURE_STATS: /* Synchronous capture overflow/link statistics query (0xAF -> 0xBF) */
    {
        uint8_t ov_type = logic_adc_info.last_overflow_type;
        uint16_t ov_cnt = 0;
        if(ov_type == LOGIC_RAM_OVER)
            ov_cnt = logic_adc_info.logic_overflow_count;
        else if(ov_type == ADC_RAM_OVER)
            ov_cnt = logic_adc_info.adc_overflow_count;
        resp_local.Logic_Cmd = CMD_GET_CAPTURE_STATS | CMD_RETURN_PARA;
        resp_local.Logic_Len = 5;
        resp_local.Logic_Status = 0x00;
        resp_local.Logic_Buf[0] = ov_type;
        resp_local.Logic_Buf[1] = (uint8_t)(ov_cnt >> 8);
        resp_local.Logic_Buf[2] = (uint8_t)(ov_cnt & 0xFFu);
        resp_local.Logic_Buf[3] = logic_adc_info.usb_status;
        len = 7;
        break;
    }
    case CMD_SET_IAP: /* Set IAP download */
        FLASH_Unlock_Fast();
        FLASH_ErasePage(CalAddr & (~(Flash_Erase_Page_Size - 1)));
        FLASH_ProgramWord(CalAddr, 0x5aa55aa5);                                 // Write download flag
        FLASH->CTLR |= ((uint32_t)0x00008000);                                  // LOCK FLASH
        FLASH->CTLR |= ((uint32_t)0x00000080);                                  // LOCK CTLR
        logic_adc_info.iap_jump_flag = 1;
        len = 0;
        break;
    default: /* Default: invalid command */
        resp_local.Logic_Cmd = 0xFA;
        resp_local.Logic_Len = 1;
        resp_local.Logic_Status = 0x00;
        len = 3;
        break;
    }

    if(len)
    {    // Non-blocking enqueue into 2-slot EP1 TX queue (P0-1)
        LOGIC_EP1_Tx_Enqueue(&resp_local);
        len = 0;
    }

    /* Re-arm EP1 OUT only after current command has completed (B06) */
    LOGIC_EP1_Rx_Rearm(is_u3, is_u2);
}

/*********************************************************************
 * @fn      LOGIC_ADC_CMD_Send
 *
 * @brief   Enqueue Logic&adc async status packet (returns 1=queued, 0=full).
 *
 * @return  1 if queued, 0 if queue full
 */
uint8_t LOGIC_ADC_CMD_Send(uint8_t cmd, uint8_t status)
{
    SENDLOGIC_PARA resp_local;
    memset(&resp_local, 0x00, sizeof(SENDLOGIC_PARA));
    resp_local.Logic_Cmd = cmd | CMD_RETURN_PARA;
    resp_local.Logic_Len = 1;
    resp_local.Logic_Status = status;
    return LOGIC_EP1_Tx_Enqueue(&resp_local);
}
/*********************************************************************
 * @fn      LOGIC_Upload_State_Reset
 *
 * @brief   Re-synchronise the upload book-keeping after the USB link has been
 *          re-negotiated (unplug, bus reset, or a USB3.0 <-> USB2.0 fallback).
 *
 *          logic_adc_info.usb_status is written by the USB ISRs only, which do
 *          not touch the upload cursors. Without this clean-up the first packets
 *          after a reconnect are taken from a stale buffer pointer / stale
 *          buffer index, and the "USB activity" LED keeps blinking because
 *          usb_trans_flag is never cleared.
 *
 * @return  none
 */
static void LOGIC_Upload_State_Reset(void)
{
    uint32_t usbss_en = NVIC_GetStatusIRQ(USBSS_IRQn);
    uint32_t usbhs_en = NVIC_GetStatusIRQ(USBHS_IRQn);

    NVIC_DisableIRQ(UHSIF_IRQn);
    NVIC_DisableIRQ(USBSS_IRQn);
    NVIC_DisableIRQ(USBHS_IRQn);
    NVIC_DisableIRQ(HSADC_IRQn);

    /* Stop both acquisition engines and reset ring-buffer state (NEW-03) */
    UHSIF_Start(DISABLE);
    UHSIF_Para_Init();
    HSADC_Cmd(DISABLE);
    HSADC->STATR = 0x07;

    /* Only reset EP1 TX queue & EP1 OUT pending flags on disconnect; when transitioning
       into U3/U2 connected, preserve any already-arrived first command so EP1 OUT never deadlocks (P0-3) */
    if(logic_adc_info.usb_status == USB_NO_CONNECT)
    {
        LOGIC_EP1_Tx_Reset();
        logic_adc_info.usb30_endp1_down = USB_SUCESEE_FLAG;
        logic_adc_info.usb20_endp1_down = USB_SUCESEE_FLAG;
    }

    /* UHSIF -> EP2 stream (reader side) */
    logic_adc_info.usb_endp2_up_count = 0;
    logic_adc_info.pusb_endp2_th0_up = USBSS_EP2_Tx_Th0_Buf;
    logic_adc_info.pusb_endp2_th1_up = USBSS_EP2_Tx_Th1_Buf;

    /* HSADC -> EP3 stream (reader side + completion queue) */
    logic_adc_info.usb30_endp3_up = USB_SUCESEE_FLAG;
    logic_adc_info.usb20_endp3_up = USB_SUCESEE_FLAG;
    logic_adc_info.usb_endp3_up_count = 0;
    adc_buf_rd = adc_buf_wr;                                                            /* drop pending frames, keep both cursors consistent */
    adc_buf_overflow = 0;
    logic_adc_info.adc_rec_total = 0;

    /* Status flags / overflow stats / activity LED */
    logic_adc_info.usb_ram_over_flag = 0;
    logic_adc_info.last_overflow_type = 0;
    logic_adc_info.logic_overflow_count = 0;
    logic_adc_info.adc_overflow_count = 0;
    logic_adc_info.usb_trans_flag = DISABLE;
    logic_adc_info.usb_trans_count = 0;
    if(logic_adc_info.usb_status == USB_NO_CONNECT)
    {
        USB_LINK_OFF();                                                                 /* link down: LED off (also stops a leftover blink) */
    }
    else
    {
        USB_LINK_ON();                                                                  /* link up: keep the LED on, do not extinguish it */
    }

    /* Restore ONLY previously enabled USB controller IRQs; never re-enable stopped UHSIF/HSADC IRQs (NEW-03) */
    if(usbss_en)
        NVIC_EnableIRQ(USBSS_IRQn);
    if(usbhs_en)
        NVIC_EnableIRQ(USBHS_IRQn);
}

/*********************************************************************
 * @fn      LOGIC_UHSIF_Main_Process
 *
 * @brief   trans Logic data.
 *
 * @return  none
 */
void LOGIC_UHSIF_Main_Process(void)
{
    uint16_t len, temp, temp1;
    static uint8_t last_usb_status = USB_NO_CONNECT;

    /* Handle deferred USB 3.0 -> USB 2.0 fallback outside TIM12 ISR (NEW-07) */
    USBSS_Fallback_Poll();

    /* Detect unplug / bus-reset / speed fallback and clean the stream state */
    if(logic_adc_info.usb_status != last_usb_status)
    {
        last_usb_status = logic_adc_info.usb_status;
        LOGIC_Upload_State_Reset();
    }

    if(logic_adc_info.usb_status == USB_U3_CONNECT)
    {    // USB3.0 connected
        if((logic_adc_info.usb30_endp2_up == USB_SUCESEE_FLAG) && logic_adc_info.usb_endp2uhsif_total)
        {                                                                                           // Buffer has data, USB can send
            uint8_t slot = (uint8_t)(logic_adc_info.usb_endp2_up_count >> 1);
            uint8_t *tx_ptr = ((logic_adc_info.usb_endp2_up_count & 0x01u) == 0u)
                              ? (USBSS_EP2_Tx_Th0_Buf + ((uint32_t)slot * DEF_BUFF_SIZE))
                              : (USBSS_EP2_Tx_Th1_Buf + ((uint32_t)slot * DEF_BUFF_SIZE));
            len = logic_adc_info.usb_uhsif_reclen_buf[logic_adc_info.usb_endp2_up_count];           // Get valid data length from DRAM
            logic_adc_info.usb_uhsif_reclen_buf[logic_adc_info.usb_endp2_up_count] = 0;             // Default clear data length
            if((len > 0) && (len <= DEF_BUFF_SIZE))
            {
                logic_adc_info.usb30_endp2_up = USB_BUSY_FLAG;                                      // Set USB3.0 endpoint 2 busy
                USBSSD->EP2_TX.UEP_TX_DMA = (uint32_t)tx_ptr;
                temp = len % DEF_USB_EP2_SS_SIZE;
                temp1 = len / DEF_USB_EP2_SS_SIZE;
                if(temp)
                {
                    temp1 += 1;
                }
                else
                {
                    temp = DEF_USB_EP2_SS_SIZE;
                }
                USBSSD->EP2_TX.UEP_TX_CHAIN_LEN = temp;
                USBSSD->EP2_TX.UEP_TX_CHAIN_EXP_NUMP = temp1;
            }
            logic_adc_info.usb_endp2_up_count++;
            __asm("fence");
            if(logic_adc_info.usb_endp2_up_count >= (DEF_UHSIF_TXBUF_CNT * 2))
            {
                logic_adc_info.usb_endp2_up_count = 0;
            }
            __asm("fence");
            NVIC_DisableIRQ(USBSS_IRQn);
            NVIC_DisableIRQ(UHSIF_IRQn);
            if(logic_adc_info.usb_endp2uhsif_total)
                logic_adc_info.usb_endp2uhsif_total--;
            NVIC_EnableIRQ(UHSIF_IRQn);
            NVIC_EnableIRQ(USBSS_IRQn);
            __asm("fence");
        }
    }
    else if(logic_adc_info.usb_status == USB_U2_CONNECT)
    {
        if((logic_adc_info.usb20_endp2_up == USB_SUCESEE_FLAG) && logic_adc_info.usb_endp2uhsif_total)
        {    // Buffer has data, USB can send
            uint8_t slot = (uint8_t)(logic_adc_info.usb_endp2_up_count >> 1);
            uint8_t *tx_ptr = ((logic_adc_info.usb_endp2_up_count & 0x01u) == 0u)
                              ? (USBSS_EP2_Tx_Th0_Buf + ((uint32_t)slot * DEF_BUFF_SIZE))
                              : (USBSS_EP2_Tx_Th1_Buf + ((uint32_t)slot * DEF_BUFF_SIZE));
            len = logic_adc_info.usb_uhsif_reclen_buf[logic_adc_info.usb_endp2_up_count];           // Get valid data length from DRAM
            logic_adc_info.usb_uhsif_reclen_buf[logic_adc_info.usb_endp2_up_count] = 0;             // Default clear data length
            if((len > 0) && (len <= DEF_BUFF_SIZE))
            {
                logic_adc_info.usb20_endp2_up = USB_BUSY_FLAG;
                USBHSD->UEP2_TX_DMA = (uint32_t)tx_ptr;
                USBHSD->UEP2_TX_LEN = len;
                USBHSD->UEP2_TX_CTRL = (USBHSD->UEP2_TX_CTRL & ~USBHS_UEP_T_RES_MASK) | USBHS_UEP_T_RES_ACK;
            }
            logic_adc_info.usb_endp2_up_count++;
            __asm("fence");
            if(logic_adc_info.usb_endp2_up_count >= (DEF_UHSIF_TXBUF_CNT * 2))
            {
                logic_adc_info.usb_endp2_up_count = 0;
            }
            __asm("fence");
            NVIC_DisableIRQ(USBHS_IRQn);
            NVIC_DisableIRQ(UHSIF_IRQn);
            if(logic_adc_info.usb_endp2uhsif_total)
                logic_adc_info.usb_endp2uhsif_total--;
            NVIC_EnableIRQ(UHSIF_IRQn);
            NVIC_EnableIRQ(USBHS_IRQn);
            __asm("fence");
        }
    }
}

/*********************************************************************
 * @fn      HSADC_IRQHandler
 *
 * @brief   HSADC Interrupt Service Function.
 *
 * @return  none
 */
void HSADC_IRQHandler(void)
{
    uint8_t buf_idx;

    if(HSADC_GetITStatus(HSADC_IT_DMAEnd))
    {
        if((HSADC->STATR & 0x10))
        {    // Buffer A ready to send; Buffer B receiving ADC
            HSADC->ADDR0 = (uint32_t)ADC_BufA;
            buf_idx = 0;                                                                            // completed buffer = A
        }
        else
        {
            HSADC->ADDR1 = (uint32_t)ADC_BufB;                                                      // Buffer B ready to send; Buffer A receiving ADC
            buf_idx = 1;                                                                            // completed buffer = B
        }
        /* Publish the completed buffer to the main loop. If both buffers are still
           un-sent (reader too slow) the newest one is dropped: the queue must never
           contain a buffer that the DMA is about to overwrite, otherwise the host
           would receive a torn frame. */
        if((uint8_t)(adc_buf_wr - adc_buf_rd) < 2)
        {
            adc_buf_queue[adc_buf_wr & 0x01] = buf_idx;
            adc_buf_wr++;
            logic_adc_info.adc_rec_total++;
        }
        else
        {
            adc_buf_overflow++;
            if(logic_adc_info.adc_overflow_count < 0xFFFFu)
            {
                logic_adc_info.adc_overflow_count++;
            }
            logic_adc_info.last_overflow_type = ADC_RAM_OVER;
        }
        HSADC_ClearITPendingBit(HSADC_IT_DMAEnd);
    }
}

/*********************************************************************
 * @fn      LOGIC_ADC_Main_Process
 *
 * @brief   trans ADC data.
 *
 * @return  none
 */
void LOGIC_ADC_Main_Process(void)
{
    uint8_t buf_idx;

    if(logic_adc_info.usb_status == USB_U3_CONNECT)
    {    // Connected as USB3.0
        if((logic_adc_info.usb30_endp3_up == USB_SUCESEE_FLAG) && logic_adc_info.adc_rec_total)
        {
            logic_adc_info.usb30_endp3_up = USB_BUSY_FLAG;                                          // Set USB3.0 endpoint 2 busy
            buf_idx = adc_buf_queue[adc_buf_rd & 0x01];                                             // buffer reported by HSADC_IRQHandler
            USBSSD->EP3_TX.UEP_TX_DMA = (uint32_t)(buf_idx ? ADC_BufB : ADC_BufA);
            USBSSD->EP3_TX.UEP_TX_CHAIN_LEN = DEF_USB_EP2_SS_SIZE;
            USBSSD->EP3_TX.UEP_TX_CHAIN_EXP_NUMP = 16;                                              // ADC_BUF_LEN/DEF_USB_EP2_SS_SIZE
            logic_adc_info.usb_endp3_up_count++;
            __asm("fence");
            NVIC_DisableIRQ(USBSS_IRQn);
            NVIC_DisableIRQ(HSADC_IRQn);
            adc_buf_rd++;
            logic_adc_info.adc_rec_total--;
            NVIC_EnableIRQ(HSADC_IRQn);
            NVIC_EnableIRQ(USBSS_IRQn);
            __asm("fence");
        }
    }
    else if(logic_adc_info.usb_status == USB_U2_CONNECT)
    {    // Connected as USB2.0
        if((logic_adc_info.usb20_endp3_up == USB_SUCESEE_FLAG) && logic_adc_info.adc_rec_total)
        {    // Buffer has data, USB can send
            logic_adc_info.usb20_endp3_up = USB_BUSY_FLAG;
            buf_idx = adc_buf_queue[adc_buf_rd & 0x01];                                             // buffer reported by HSADC_IRQHandler
            USBHSD->UEP3_TX_DMA = (uint32_t)(buf_idx ? ADC_BufB : ADC_BufA);
            USBHSD->UEP3_TX_LEN = ADC_BUF_LEN;
            USBHSD->UEP3_TX_CTRL = (USBHSD->UEP3_TX_CTRL & ~USBHS_UEP_T_RES_MASK) | USBHS_UEP_T_RES_ACK;
            logic_adc_info.usb_endp3_up_count++;
            __asm("fence");
            NVIC_DisableIRQ(USBHS_IRQn);
            NVIC_DisableIRQ(HSADC_IRQn);
            adc_buf_rd++;
            logic_adc_info.adc_rec_total--;
            NVIC_EnableIRQ(HSADC_IRQn);
            NVIC_EnableIRQ(USBHS_IRQn);
            __asm("fence");
        }
    }
}

/*********************************************************************
 * @fn      LOGIC_ADC_RAMOVER_Process
 *
 * @brief   ram over process.
 *
 * @return  none
 */
void LOGIC_ADC_RAMOVER_Process(void)
{
    if((logic_adc_info.usb_endp2uhsif_total >= 8 * 2) || (logic_adc_info.logic_overflow_count > 0))
    {
        logic_adc_info.last_overflow_type = LOGIC_RAM_OVER;
        /* Report / print ONCE per acquisition session; only latch flag when 0xBD actually enqueues (P0-1). */
        if(logic_adc_info.usb_ram_over_flag == 0)
        {
            if(LOGIC_ADC_CMD_Send(CMD_LOGIC_OVER, LOGIC_RAM_OVER))
            {
                DBG_PRINT("logic_over\n");
                logic_adc_info.usb_ram_over_flag = 1;
            }
        }
    }
    if((logic_adc_info.adc_rec_total >= 2) || (logic_adc_info.adc_overflow_count > 0))
    {
        logic_adc_info.last_overflow_type = ADC_RAM_OVER;
        if(logic_adc_info.usb_ram_over_flag == 0)
        {
            if(LOGIC_ADC_CMD_Send(CMD_LOGIC_OVER, ADC_RAM_OVER))
            {
                DBG_PRINT("adc_over %d\n", adc_buf_overflow);                   /* dropped frames since last start / reconnect */
                logic_adc_info.usb_ram_over_flag = 1;
            }
        }
    }
}

/*********************************************************************
 * @fn      Get_Flash_Size
 *
 * @brief   get flash size init 8K.
 *
 * @return  none
 */
void Get_Flash_Size(void)
{
    if(((*(volatile uint32_t*)FLASH_CFGR0_BASE) & (1 << 28)) != 0)
    {
        Flash_Erase_Page_Size = Size_8KB;
    }
    else
    {
        Flash_Erase_Page_Size = Size_4KB;
    }
}

/*********************************************************************
 * @fn      IAP_JUMP_Process
 *
 * @brief   reset mcu input iap.
 *
 * @return  none
 */
void IAP_JUMP_Process(void)
{
    if(logic_adc_info.iap_jump_flag)
    {
        DBG_PRINT("reset\n");
        Delay_Ms(10);
        NVIC_SystemReset();
        while(1);
    }
}



/*********************************************************************
 * @fn      TIM1_INT_Init
 *
 * @brief   Initializes TIM1 output .
 *
 * @param   none.
 *
 * @return  none
 */
void TIM1_INT_Init( u16 arr, u16 psc)
{
    TIM_TimeBaseInitTypeDef TIM_TimeBaseInitStructure={0};

    RCC_HB2PeriphClockCmd(RCC_HB2Periph_TIM1, ENABLE );

    TIM_TimeBaseInitStructure.TIM_Period = arr;
    TIM_TimeBaseInitStructure.TIM_Prescaler = psc;
    TIM_TimeBaseInitStructure.TIM_ClockDivision = TIM_CKD_DIV1;
    TIM_TimeBaseInitStructure.TIM_CounterMode = TIM_CounterMode_Up;
    TIM_TimeBaseInitStructure.TIM_RepetitionCounter = 10;
    TIM_TimeBaseInit( TIM1, &TIM_TimeBaseInitStructure);

    TIM_ClearITPendingBit( TIM1, TIM_IT_Update );

	NVIC_SetPriority(TIM1_UP_IRQn, V5F_IRQ_PRIO(7, 0));
	NVIC_EnableIRQ(TIM1_UP_IRQn);

    TIM_ITConfig(TIM1, TIM_IT_Update, ENABLE);
    TIM_Cmd( TIM1, ENABLE );
}


/*********************************************************************
 * @fn      TIM1_UP_IRQHandler
 *
 * @brief   This function handles TIM1 UP exception.
 *
 *
 * @return  none
 */
void TIM1_UP_IRQHandler(void) __attribute__((interrupt("WCH-Interrupt-fast")));
void TIM1_UP_IRQHandler(void)
{
    if(TIM_GetITStatus(TIM1, TIM_IT_Update)==SET)
    {
        if( logic_adc_info.usb_trans_flag ){
            logic_adc_info.usb_trans_count++;
            if( logic_adc_info.usb_trans_count &0x01 ){
                USB_LINK_OFF( );
            }
            else{
                USB_LINK_ON( );
            }
        }
    }
    TIM_ClearITPendingBit( TIM1, TIM_IT_Update );
}


/*********************************************************************
 * @fn      Led_Time_Init
 *
 * @brief   This function  TIM1 Init.
 *
 *
 * @return  none
 */
void Led_Time_Init( void )
{
    TIM1_INT_Init( 10000, 400 );
    TIM_Cmd( TIM1, ENABLE );
}