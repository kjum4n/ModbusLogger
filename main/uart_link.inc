// Called by the same exclusive bus owner as the FTDI path. Never auto-switch buses.
static serial_hw_t hw;
static esp_err_t link_format(const cdc_acm_line_coding_t *line){
    if(!hw.enabled)return cdc_acm_host_line_coding_set(port,(cdc_acm_line_coding_t *)line);
    if(line->dwDTERate<1200||line->dwDTERate>115200)return ESP_ERR_INVALID_ARG;
    uart_config_t cfg={
        .baud_rate=(int)line->dwDTERate,
        .data_bits=line->bDataBits==7?UART_DATA_7_BITS:UART_DATA_8_BITS,
        .parity=line->bParityType==1?UART_PARITY_ODD:line->bParityType==2?UART_PARITY_EVEN:UART_PARITY_DISABLE,
        .stop_bits=line->bCharFormat==2?UART_STOP_BITS_2:UART_STOP_BITS_1,
        .flow_ctrl=UART_HW_FLOWCTRL_DISABLE,.source_clk=UART_SCLK_DEFAULT
    };
    esp_err_t e=uart_param_config(UART_NUM_1,&cfg);
    if(e==ESP_OK)e=uart_set_mode(UART_NUM_1,UART_MODE_RS485_HALF_DUPLEX);
    return e;
}
static esp_err_t start_sp3485(void){
    if(!serial_hw_valid(hw))return ESP_ERR_INVALID_ARG;
    esp_err_t e=gpio_set_level(hw.de,0);
    if(e==ESP_OK)e=gpio_set_direction(hw.de,GPIO_MODE_OUTPUT);
    if(e==ESP_OK)e=uart_driver_install(UART_NUM_1,4096,0,0,NULL,0);
    cdc_acm_line_coding_t initial={.dwDTERate=9600,.bCharFormat=2,.bDataBits=8};
    if(e==ESP_OK)e=link_format(&initial);
    if(e==ESP_OK)e=uart_set_pin(UART_NUM_1,hw.tx,hw.rx,hw.de,UART_PIN_NO_CHANGE);
    return e;
}
static void link_flush(void){
    if(hw.enabled)uart_flush_input(UART_NUM_1);
    else xStreamBufferReset(rx_bytes);
}
static esp_err_t link_tx(uint8_t *data,size_t n,uint32_t ms){
    if(!hw.enabled)return cdc_acm_host_data_tx_blocking(port,data,n,ms);
    if(uart_write_bytes(UART_NUM_1,data,n)!=(int)n)return ESP_FAIL;
    return uart_wait_tx_done(UART_NUM_1,pdMS_TO_TICKS(ms));
}
static size_t link_rx(uint8_t *data,size_t n,TickType_t ticks){
    if(!hw.enabled)return xStreamBufferReceive(rx_bytes,data,n,ticks);
    int got=uart_read_bytes(UART_NUM_1,data,n,ticks);
    if(got<=0)return 0;
    bus_rx_packets++;
    return (size_t)got;
}
