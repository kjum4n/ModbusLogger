#include <assert.h>
#define CONFIG_LOGGER_RGB_GPIO 12
#include "sp3485.h"
int main(void){
 for(int a=0;a<49;a++)for(int b=0;b<49;b++)for(int c=0;c<49;c++){
    int ok=a>=4&&a<=18&&b>=4&&b<=18&&c>=4&&c<=18&&a!=12&&b!=12&&c!=12&&a!=b&&b!=c&&a!=c;
    assert(serial_hw_valid((serial_hw_t){1,a,b,c})==ok);
 }
 assert(!serial_hw_valid((serial_hw_t){2,17,18,16}));
}
