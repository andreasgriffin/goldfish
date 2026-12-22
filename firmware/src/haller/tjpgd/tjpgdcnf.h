/* TJpgDec configuration for Haller's row source: grayscale output, 32-bit barrel shifter. The functions are renamed
   so that this copy never clashes with LVGL's (lvgl/src/libs/tjpgd, compiled when LV_USE_TJPGD is set). */
#define JD_SZBUF 512
#define JD_FORMAT 2
#define JD_USE_SCALE 0
#define JD_TBLCLIP 1
#define JD_FASTDECODE 1
#define jd_prepare haller_jd_prepare
#define jd_decomp haller_jd_decomp
#define jd_mcu_load haller_jd_mcu_load
#define jd_mcu_output haller_jd_mcu_output
#define jd_restart haller_jd_restart
