#include "modbus_codec.h"
#include <math.h>
#include <string.h>
uint16_t mb_crc16(const uint8_t *p,size_t n){uint16_t crc=0xffff;for(size_t i=0;i<n;i++){crc^=p[i];for(int b=0;b<8;b++)crc=(crc&1)?(crc>>1)^0xA001:crc>>1;}return crc;}
size_t mb_build_read(uint8_t slave,uint8_t function,uint16_t address,uint16_t count,uint8_t out[8]){
 if((uint32_t)address+count>65536u||!out||slave<1||slave>247||(function<1||function>4)||count<1||count>(function<=2?2000:125))return 0;
 out[0]=slave;out[1]=function;out[2]=address>>8;out[3]=address;out[4]=count>>8;out[5]=count;uint16_t crc=mb_crc16(out,6);out[6]=crc;out[7]=crc>>8;return 8;
}
mb_result_t mb_parse_read(const uint8_t *frame,size_t n,uint8_t slave,uint8_t fn,uint16_t count,const uint8_t **data){
 if(data) *data=NULL;
 if(!frame||n<5) return MB_SHORT;
 uint16_t crc=mb_crc16(frame,n-2);if(frame[n-2]!=(uint8_t)crc||frame[n-1]!=(uint8_t)(crc>>8))return MB_CRC;
 if(frame[0]!=slave)return MB_SLAVE;
 if(frame[1]==(fn|0x80))return n==5?MB_EXCEPTION:MB_LENGTH;
 if(frame[1]!=fn)return MB_FUNCTION;
 if(count<1||count>(fn<=2?2000:125)||frame[2]!=(uint8_t)(fn<=2?(count+7)/8:2*count)||n!=(size_t)frame[2]+5)return MB_LENGTH;
 if(data) *data=&frame[3];
 return MB_OK;
}
mb_result_t mb_decode(const uint8_t *input,size_t n,mb_value_type_t type,mb_order_t order,double k,double b,double *value){
 if(!input||!value||!isfinite(k)||!isfinite(b))return MB_FORMAT;
 size_t width=(type==MB_U16||type==MB_I16)?2:(type==MB_FLOAT64?8:4);
 if(n<width)return MB_SHORT;
 uint8_t x[8];memcpy(x,input,width);
 if(width>2){
  if(order==MB_BADC){for(size_t i=0;i<width;i+=2){uint8_t t=x[i];x[i]=x[i+1];x[i+1]=t;}}
  else if(order==MB_CDAB){for(size_t i=0;i<width/2;i++){uint8_t t=x[i];x[i]=x[i+width/2];x[i+width/2]=t;}}
  else if(order==MB_DCBA){for(size_t i=0;i<width/2;i++){uint8_t t=x[i];x[i]=x[width-1-i];x[width-1-i]=t;}}
 }
 uint64_t bits=0;for(size_t i=0;i<width;i++)bits=(bits<<8)|x[i];double raw=0;
 switch(type){
 case MB_U16:raw=(uint16_t)bits;break;
 case MB_I16:raw=(int16_t)(uint16_t)bits;break;
 case MB_U32:raw=(uint32_t)bits;break;
 case MB_I32:raw=(int32_t)(uint32_t)bits;break;
 case MB_FLOAT32:{uint32_t u=(uint32_t)bits;float f;memcpy(&f,&u,4);raw=f;break;}
 case MB_FLOAT64:{double d;memcpy(&d,&bits,8);raw=d;break;}
 default:return MB_FORMAT;
 }
 *value=raw*k+b;return isfinite(*value)?MB_OK:MB_FORMAT;
}
const char *mb_result_name(mb_result_t r){switch(r){case MB_OK:return "OK";case MB_SHORT:return "SHORT";case MB_SLAVE:return "WRONG_SLAVE";case MB_FUNCTION:return "WRONG_FUNCTION";case MB_EXCEPTION:return "MODBUS_EXCEPTION";case MB_LENGTH:return "INVALID_LENGTH";case MB_CRC:return "CRC_ERROR";default:return "INVALID_FORMAT";}}
int mb_selftest(void){
 uint8_t request[8];if(mb_build_read(1,3,100,1,request)!=8)return 1;
 if(mb_crc16(request,8)!=0)return 2;
 uint8_t response[7]={1,3,2,0x12,0xF4,0,0};uint16_t crc=mb_crc16(response,5);response[5]=crc;response[6]=crc>>8;
 const uint8_t *bytes=NULL;if(mb_parse_read(response,7,1,3,1,&bytes)!=MB_OK)return 3;
 double v;if(mb_decode(bytes,2,MB_U16,MB_ABCD,0.01,0,&v)!=MB_OK||fabs(v-48.52)>1e-6)return 4;
 response[3]^=1;if(mb_parse_read(response,7,1,3,1,&bytes)!=MB_CRC)return 5;
 const uint8_t f32[]={0x42,0x48,0x00,0x00};if(mb_decode(f32,4,MB_FLOAT32,MB_ABCD,1,0,&v)!=MB_OK||fabs(v-50.)>1e-6)return 6;
 return 0;
}
