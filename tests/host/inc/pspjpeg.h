#pragma once
typedef unsigned char u8; typedef unsigned int SceSize;
int sceJpegInitMJpeg(void); int sceJpegFinishMJpeg(void); int sceJpegCreateMJpeg(int,int); int sceJpegDeleteMJpeg(void);
int sceJpegDecodeMJpeg(u8*,SceSize,void*,int);
