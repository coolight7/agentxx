/// stable-diffusion.cpp 的静态库只带 stb_image 的解码实现，没有带 PNG 写出的实现，
/// 链接 stbi_write_png 会报找不到符号。这里单独编译一份写出实现给 sd_engine 用。
///
/// 只允许这一个源文件定义 STB_IMAGE_WRITE_IMPLEMENTATION，否则会出现重复符号。
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
