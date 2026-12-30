/**
 * @file bitmap_overlay.cpp
 * @brief BitmapOverlay 的 PIMPL 实现（内置点阵字体时间戳叠加）
 */
#include "camera_toolkit/infra/bitmap_overlay.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <ctime>

#include "camera_toolkit/core/logger.h"

namespace camera_toolkit {

namespace {

constexpr int ASCII_MAX = 127; /**< ASCII最大值 */

/**
 * @brief 小字符绘制数据结构体
 */
struct DrawChar {
  unsigned char ascii;     /**< ASCII码 */
  unsigned char pix[8][7]; /**< 像素数据(8行7列) */
};

/**
 * @brief 大字符绘制数据结构体
 */
struct BigChar {
  unsigned char ascii;       /**< ASCII码 */
  unsigned char pix[16][14]; /**< 像素数据(16行14列) */
};

/**
 * @brief 字符绘制表(小字符)
 */
static const DrawChar drawTable[] = {
    {' ',
     {{0, 0, 0, 0, 0, 0, 0},
      {0, 0, 0, 0, 0, 0, 0},
      {0, 0, 0, 0, 0, 0, 0},
      {0, 0, 0, 0, 0, 0, 0},
      {0, 0, 0, 0, 0, 0, 0},
      {0, 0, 0, 0, 0, 0, 0},
      {0, 0, 0, 0, 0, 0, 0},
      {0, 0, 0, 0, 0, 0, 0}}},
    {'0',
     {{0, 0, 1, 1, 1, 0, 0},
      {0, 1, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 2, 2, 1},
      {1, 2, 1, 2, 1, 2, 1},
      {1, 2, 1, 2, 1, 2, 1},
      {1, 2, 2, 1, 1, 2, 1},
      {0, 1, 2, 2, 2, 1, 0},
      {0, 0, 1, 1, 1, 0, 0}}},
    {'1',
     {{0, 0, 0, 1, 0, 0, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 1, 2, 2, 1, 0, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 1, 2, 2, 2, 1, 0},
      {0, 0, 1, 1, 1, 0, 0}}},
    {'2',
     {{0, 0, 1, 1, 1, 0, 0},
      {0, 1, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 1, 2, 1},
      {0, 1, 1, 2, 2, 1, 0},
      {0, 1, 2, 1, 1, 0, 0},
      {1, 2, 1, 1, 1, 1, 0},
      {1, 2, 2, 2, 2, 2, 1},
      {0, 1, 1, 1, 1, 1, 0}}},
    {'3',
     {{0, 0, 1, 1, 1, 0, 0},
      {0, 1, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 1, 2, 1},
      {0, 1, 1, 2, 2, 1, 0},
      {0, 1, 0, 1, 1, 2, 1},
      {1, 2, 1, 1, 1, 2, 1},
      {0, 1, 2, 2, 2, 1, 0},
      {0, 0, 1, 1, 1, 0, 0}}},
    {'4',
     {{0, 0, 0, 0, 1, 0, 0},
      {0, 0, 0, 1, 2, 1, 0},
      {0, 0, 1, 2, 2, 1, 0},
      {0, 1, 2, 1, 2, 1, 0},
      {1, 2, 2, 2, 2, 2, 1},
      {0, 1, 1, 1, 2, 1, 0},
      {0, 0, 0, 1, 2, 1, 0},
      {0, 0, 0, 0, 1, 0, 0}}},
    {'5',
     {{0, 1, 1, 1, 1, 1, 0},
      {1, 2, 2, 2, 2, 2, 1},
      {1, 2, 1, 1, 1, 1, 0},
      {1, 2, 2, 2, 2, 1, 0},
      {0, 1, 1, 1, 1, 2, 0},
      {0, 1, 1, 1, 1, 2, 0},
      {1, 2, 2, 2, 2, 1, 0},
      {0, 1, 1, 1, 1, 0, 0}}},
    {'6',
     {{0, 0, 1, 1, 1, 1, 0},
      {0, 1, 2, 2, 2, 2, 1},
      {1, 2, 1, 1, 1, 1, 0},
      {1, 2, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 1, 1, 1, 2, 1},
      {0, 1, 2, 2, 2, 1, 0},
      {0, 0, 1, 1, 1, 0, 0}}},
    {'7',
     {{0, 1, 1, 1, 1, 1, 0},
      {1, 2, 2, 2, 2, 2, 1},
      {0, 1, 1, 1, 1, 2, 1},
      {0, 0, 0, 1, 2, 1, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 1, 2, 1, 0, 0, 0},
      {0, 1, 2, 1, 0, 0, 0},
      {0, 0, 1, 0, 0, 0, 0}}},
    {'8',
     {{0, 0, 1, 1, 1, 0, 0},
      {0, 1, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 1, 2, 1},
      {0, 1, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 1, 1, 1, 2, 1},
      {0, 1, 2, 2, 2, 1, 0},
      {0, 0, 1, 1, 1, 0, 0}}},
    {'9',
     {{0, 0, 1, 1, 1, 0, 0},
      {0, 1, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 1, 2, 1},
      {0, 1, 2, 2, 2, 2, 1},
      {0, 1, 1, 1, 1, 2, 1},
      {1, 2, 1, 1, 1, 2, 1},
      {0, 1, 2, 2, 2, 1, 0},
      {0, 0, 1, 1, 1, 0, 0}}},
    {':',
     {{0, 0, 1, 1, 0, 0, 0},
      {0, 1, 2, 2, 1, 0, 0},
      {0, 1, 2, 2, 1, 0, 0},
      {0, 0, 1, 1, 0, 0, 0},
      {0, 0, 1, 1, 0, 0, 0},
      {0, 1, 2, 2, 1, 0, 0},
      {0, 1, 2, 2, 1, 0, 0},
      {0, 0, 1, 1, 0, 0, 0}}},
    {'-',
     {{0, 0, 0, 0, 0, 0, 0},
      {0, 0, 0, 0, 0, 0, 0},
      {0, 0, 1, 1, 1, 0, 0},
      {0, 1, 2, 2, 2, 1, 0},
      {0, 0, 1, 1, 1, 0, 0},
      {0, 0, 0, 0, 0, 0, 0},
      {0, 0, 0, 0, 0, 0, 0},
      {0, 0, 0, 0, 0, 0, 0}}},
    {'(',
     {{0, 0, 0, 1, 0, 0, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 1, 2, 1, 0, 0, 0},
      {0, 1, 2, 1, 0, 0, 0},
      {0, 1, 2, 1, 0, 0, 0},
      {0, 1, 2, 1, 0, 0, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 0, 0, 1, 0, 0, 0}}},
    {')',
     {{0, 0, 0, 1, 0, 0, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 0, 0, 1, 2, 1, 0},
      {0, 0, 0, 1, 2, 1, 0},
      {0, 0, 0, 1, 2, 1, 0},
      {0, 0, 0, 1, 2, 1, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 0, 0, 1, 0, 0, 0}}},
    {'A',
     {{0, 0, 1, 1, 1, 0, 0},
      {0, 1, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 2, 2, 2, 2, 1},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {0, 1, 0, 0, 0, 1, 0}}},
    {'B',
     {{0, 1, 1, 1, 1, 0, 0},
      {1, 2, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 2, 2, 2, 1, 0},
      {0, 1, 1, 1, 1, 0, 0}}},
    {'C',
     {{0, 0, 1, 1, 1, 0, 0},
      {0, 1, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 1, 0, 0, 1, 0},
      {1, 2, 1, 0, 0, 1, 0},
      {1, 2, 1, 1, 1, 2, 1},
      {0, 1, 2, 2, 2, 1, 0},
      {0, 0, 1, 1, 1, 0, 0}}},
    {'D',
     {{0, 1, 1, 1, 1, 0, 0},
      {1, 2, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 2, 2, 2, 1, 0},
      {0, 1, 1, 1, 1, 0, 0}}},
    {'E',
     {{0, 1, 1, 1, 1, 1, 0},
      {1, 2, 2, 2, 2, 2, 1},
      {1, 2, 1, 1, 1, 1, 0},
      {1, 2, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 1, 0, 0},
      {1, 2, 1, 1, 1, 1, 0},
      {1, 2, 2, 2, 2, 2, 1},
      {0, 1, 1, 1, 1, 1, 0}}},
    {'F',
     {{0, 1, 1, 1, 1, 1, 0},
      {1, 2, 2, 2, 2, 2, 1},
      {1, 2, 1, 1, 1, 1, 0},
      {1, 2, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 1, 0, 0},
      {1, 2, 1, 0, 0, 0, 0},
      {1, 2, 1, 0, 0, 0, 0},
      {0, 1, 0, 0, 0, 0, 0}}},
    {'G',
     {{0, 0, 1, 1, 1, 0, 0},
      {0, 1, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 1, 1, 1, 1, 0},
      {1, 2, 1, 2, 2, 2, 1},
      {1, 2, 1, 1, 1, 2, 1},
      {0, 1, 2, 2, 2, 1, 0},
      {0, 0, 1, 1, 1, 0, 0}}},
    {'H',
     {{0, 1, 0, 0, 0, 1, 0},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 2, 2, 2, 2, 1},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {0, 1, 0, 0, 0, 1, 0}}},
    {'I',
     {{0, 0, 1, 1, 1, 0, 0},
      {0, 1, 2, 2, 2, 1, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 1, 2, 2, 2, 1, 0},
      {0, 0, 1, 1, 1, 0, 0}}},
    {'J',
     {{0, 0, 1, 1, 1, 1, 0},
      {0, 1, 2, 2, 2, 2, 1},
      {0, 0, 1, 1, 1, 2, 1},
      {0, 0, 0, 0, 1, 2, 1},
      {0, 1, 0, 0, 1, 2, 1},
      {1, 2, 1, 1, 1, 2, 1},
      {0, 1, 2, 2, 2, 1, 0},
      {0, 0, 1, 1, 1, 0, 0}}},
    {'K',
     {{0, 1, 0, 0, 0, 1, 0},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 1, 2, 1, 0},
      {1, 2, 1, 2, 1, 0, 0},
      {1, 2, 2, 2, 1, 0, 0},
      {1, 2, 1, 1, 2, 1, 0},
      {1, 2, 1, 0, 1, 2, 1},
      {0, 1, 0, 0, 0, 1, 0}}},
    {'L',
     {{0, 1, 0, 0, 0, 0, 0},
      {1, 2, 1, 0, 0, 0, 0},
      {1, 2, 1, 0, 0, 0, 0},
      {1, 2, 1, 0, 0, 0, 0},
      {1, 2, 1, 0, 0, 0, 0},
      {1, 2, 1, 1, 1, 0, 0},
      {1, 2, 2, 2, 2, 1, 0},
      {0, 1, 1, 1, 1, 0, 0}}},
    {'M',
     {{0, 1, 1, 0, 1, 1, 0},
      {1, 2, 2, 1, 2, 2, 1},
      {1, 2, 1, 2, 1, 2, 1},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {0, 1, 0, 0, 0, 1, 0}}},
    {'N',
     {{0, 1, 0, 0, 0, 1, 0},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 2, 1, 1, 2, 1},
      {1, 2, 1, 2, 1, 2, 1},
      {1, 2, 1, 1, 2, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {0, 1, 0, 0, 0, 1, 0}}},
    {'O',
     {{0, 0, 1, 1, 1, 0, 0},
      {0, 1, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 1, 1, 2, 1},
      {0, 1, 2, 2, 2, 1, 0},
      {0, 0, 1, 1, 1, 0, 0}}},
    {'P',
     {{0, 1, 1, 1, 1, 0, 0},
      {1, 2, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 1, 0, 0},
      {1, 2, 1, 0, 0, 0, 0},
      {1, 2, 1, 0, 0, 0, 0},
      {0, 1, 0, 0, 0, 0, 0}}},
    {'R',
     {{0, 1, 1, 1, 1, 0, 0},
      {1, 2, 2, 2, 2, 1, 0},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 2, 2, 2, 1, 0},
      {1, 2, 1, 2, 1, 0, 0},
      {1, 2, 1, 1, 2, 1, 0},
      {1, 2, 1, 0, 1, 2, 1},
      {0, 1, 0, 0, 0, 1, 0}}},
    {'S',
     {{0, 0, 1, 1, 1, 1, 0},
      {0, 1, 2, 2, 2, 2, 1},
      {1, 2, 1, 1, 1, 1, 0},
      {0, 1, 2, 2, 2, 1, 0},
      {0, 0, 1, 1, 1, 2, 1},
      {0, 1, 1, 1, 1, 2, 1},
      {1, 2, 2, 2, 2, 1, 0},
      {0, 1, 1, 1, 1, 0, 0}}},
    {'T',
     {{0, 1, 1, 1, 1, 1, 0},
      {1, 2, 2, 2, 2, 2, 1},
      {0, 1, 1, 2, 1, 1, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 0, 0, 1, 0, 0, 0}}},
    {'U',
     {{0, 1, 0, 0, 0, 1, 0},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 1, 1, 2, 1},
      {0, 1, 2, 2, 2, 2, 1},
      {0, 0, 1, 1, 1, 1, 0}}},
    {'V',
     {{0, 1, 0, 0, 0, 1, 0},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {0, 1, 2, 1, 2, 1, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 0, 0, 1, 0, 0, 0}}},
    {'W',
     {{0, 1, 0, 0, 0, 1, 0},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 0, 1, 2, 1},
      {1, 2, 1, 1, 1, 2, 1},
      {1, 2, 1, 2, 1, 2, 1},
      {1, 2, 1, 2, 1, 2, 1},
      {0, 1, 2, 1, 2, 1, 0},
      {0, 0, 1, 0, 1, 0, 0}}},
    {'X',
     {{0, 1, 0, 0, 0, 1, 0},
      {1, 2, 1, 0, 1, 2, 1},
      {0, 1, 2, 1, 2, 1, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 1, 2, 1, 2, 1, 0},
      {1, 2, 1, 0, 1, 2, 1},
      {0, 1, 0, 0, 0, 1, 0}}},
    {'Y',
     {{0, 1, 0, 0, 0, 1, 0},
      {1, 2, 1, 0, 1, 2, 1},
      {0, 1, 2, 1, 2, 1, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 0, 0, 1, 0, 0, 0}}},
    {'Z',
     {{0, 1, 1, 1, 1, 1, 0},
      {1, 2, 2, 2, 2, 2, 1},
      {0, 1, 1, 1, 2, 1, 0},
      {0, 0, 1, 2, 1, 0, 0},
      {0, 1, 2, 1, 0, 0, 0},
      {1, 2, 1, 1, 1, 1, 0},
      {1, 2, 2, 2, 2, 2, 1},
      {0, 1, 1, 1, 1, 1, 0}}},
};

constexpr size_t DRAW_TABLE_SIZE = sizeof(drawTable) / sizeof(DrawChar); /**< 绘制表大小 */

// 字符查找表
static std::array<const unsigned char*, ASCII_MAX> smallCharArrPtr; /**< 小字符指针表 */
static std::array<const unsigned char*, ASCII_MAX> bigCharArrPtr;   /**< 大字符指针表 */
static std::array<BigChar, DRAW_TABLE_SIZE> bigTable;               /**< 大字符表 */
static bool initialized = false;                                    /**< 初始化标志 */

/**
 * @brief 初始化字符绘制表
 */
void initializeChars() {
  if (initialized) return;

  // 构建大字符表
  for (size_t i = 0; i < DRAW_TABLE_SIZE; i++) {
    bigTable[i].ascii = drawTable[i].ascii;
    for (int x = 0; x < 14; x++) {
      for (int y = 0; y < 16; y++) {
        bigTable[i].pix[y][x] = drawTable[i].pix[y / 2][x / 2];
      }
    }
  }

  // 初始化所有字符指针为空格
  for (int i = 0; i < ASCII_MAX; i++) {
    smallCharArrPtr[i] = &drawTable[0].pix[0][0];
    bigCharArrPtr[i] = &bigTable[0].pix[0][0];
  }

  // 构建查找表
  for (size_t i = 0; i < DRAW_TABLE_SIZE; i++) {
    int ascii = static_cast<int>(drawTable[i].ascii);
    smallCharArrPtr[ascii] = &drawTable[i].pix[0][0];
    bigCharArrPtr[ascii] = &bigTable[i].pix[0][0];
  }

  initialized = true;
}

/**
 * @brief 绘制画布：按 stride 逐行寻址，所有写入严格限制在有效像素区域内
 */
struct Canvas {
  unsigned char* data = nullptr;
  std::size_t stride = 0;
  int width = 0;
  int height = 0;
};

/**
 * @brief 绘制指定长度的文本（自动裁剪到画布，不触碰行尾填充）
 * @param canvas 目标画布（Y 平面）
 * @param startX 起始X坐标
 * @param startY 起始Y坐标
 * @param text 文本内容
 * @param len 文本长度
 * @param factor 放大因子(0=小, 1=大)
 */
void drawTextN(const Canvas& canvas, int startX, int startY, const char* text, int len, unsigned int factor) {
  if (canvas.data == nullptr || canvas.width <= 0 || canvas.height <= 0 || text == nullptr || len <= 0) return;
  const int glyphW = 7 * static_cast<int>(factor + 1);
  const int glyphH = 8 * static_cast<int>(factor + 1);

  if (startX > canvas.width / 2) {
    startX -= len * glyphW;
  }
  if (startX < 0 || startX >= canvas.width) return;
  if (startX + len * glyphW >= canvas.width) {
    len = (canvas.width - startX - 1) / glyphW;
    if (len <= 0) return;
  }

  const auto& charArrPtr = factor ? bigCharArrPtr : smallCharArrPtr;
  for (int pos = 0; pos < len; pos++) {
    int posCheck = static_cast<int>(static_cast<unsigned char>(text[pos]));
    if (posCheck >= ASCII_MAX) posCheck = ' ';
    const unsigned char* glyph = charArrPtr[posCheck];
    const int baseX = startX + pos * glyphW;
    for (int gy = 0; gy < glyphH; ++gy) {
      const int y = startY + gy;
      if (y < 0 || y >= canvas.height) continue;
      const unsigned char* glyphRow = glyph + gy * glyphW;
      unsigned char* dstRow = canvas.data + static_cast<std::size_t>(y) * canvas.stride;
      for (int gx = 0; gx < glyphW; ++gx) {
        const int x = baseX + gx;
        if (x < 0 || x >= canvas.width) continue;
        const unsigned char pixel = glyphRow[gx];
        if (pixel == 1) {
          dstRow[x] = 0;
        } else if (pixel == 2) {
          dstRow[x] = 255;
        }
      }
    }
  }
}

/**
 * @brief 绘制完整文本(支持换行)
 * @param canvas 目标画布（Y 平面）
 * @param startX 起始X坐标
 * @param startY 起始Y坐标
 * @param text 文本内容(使用\\n作为换行符)
 * @param factor 放大因子(0=小, 1=大)
 */
void drawTextFull(const Canvas& canvas, int startX, int startY, const char* text, unsigned int factor) {
  if (text == nullptr) return;
  constexpr const char* NEWLINE = "\\n";
  int numNl = 0;
  const char* end = text;
  const int lineSpace = static_cast<int>(factor + 1) * 9;

  while ((end = strstr(end, NEWLINE)) != nullptr) {
    numNl++;
    end += 2;
  }

  startY -= lineSpace * numNl;

  const char* begin = text;
  end = text;
  while ((end = strstr(end, NEWLINE)) != nullptr) {
    drawTextN(canvas, startX, startY, begin, static_cast<int>(end - begin), factor);
    end += 2;
    begin = end;
    startY += lineSpace;
  }
  drawTextN(canvas, startX, startY, begin, static_cast<int>(strlen(begin)), factor);
}

}  // anonymous namespace

/**
 * @brief BitmapOverlay 的 PIMPL 实现
 */
class BitmapOverlay::Impl {
 public:
  /**
   * @brief 构造函数
   * @param params 叠加参数
   * @param clock  时钟抽象（当前显示串直接取墙钟，clock 为未来确定性测试预留）
   */
  Impl(const OverlayParams& params, std::shared_ptr<IClock> clock)
      : params_(params), clock_(std::move(clock)) {
    initializeChars();
    log::info("BitmapOverlay opened");
  }

  /**
   * @brief 析构函数
   */
  ~Impl() { log::info("BitmapOverlay closed"); }

  /**
   * @brief 在帧的 Y 平面上原地绘制当前时间戳
   * @param frame 目标帧（其 data() 视为 Y 平面）
   * @return 成功返回 ok()；空帧返回 InvalidArgument
   */
  Result<void> apply(FrameBuffer& frame) {
    if (frame.data() == nullptr || frame.size() == 0 || frame.planeCount() == 0) {
      return makeError(ErrorCode::InvalidArgument, "empty frame");
    }
    const FrameFormat& fmt = frame.format();
    if (fmt.pixelFormat != PixelFormat::YUV420 || !isValidFormat(fmt)) {
      return makeError(ErrorCode::InvalidArgument, "overlay requires a valid YUV420 frame");
    }
    const PlaneLayout& y = frame.planeLayout(0);
    const std::size_t rows = planeRows(fmt.pixelFormat, fmt.height, 0);
    const std::size_t rowBytes = planeRowBytes(fmt.pixelFormat, fmt.width, 0);
    if (y.stride < rowBytes || rows == 0 || y.bytes < (rows - 1) * y.stride + rowBytes) {
      return makeError(ErrorCode::InvalidArgument, "invalid Y plane layout");
    }
    if (y.offset > frame.capacity() || y.bytes > frame.capacity() - y.offset) {
      return makeError(ErrorCode::InvalidArgument, "Y plane exceeds frame capacity");
    }

    // 显示串直接取墙钟；clock_ 注入为未来确定性测试预留
    time_t captureTime = std::time(nullptr);
    char timestamp[64];
    struct tm tmBuf{};
#if defined(_WIN32)
    localtime_s(&tmBuf, &captureTime);
#else
    localtime_r(&captureTime, &tmBuf);
#endif
    if (strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S (%Z)", &tmBuf) == 0) {
      (void)strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", &tmBuf);
    }

    Canvas canvas;
    canvas.data = frame.data() + y.offset;
    canvas.stride = y.stride;
    canvas.width = fmt.width;
    canvas.height = std::min(fmt.height, static_cast<int>(rows));
    drawTextFull(canvas, params_.startX, params_.startY, timestamp, params_.factor);
    return ok();
  }

 private:
  OverlayParams params_;          /**< 叠加参数 */
  std::shared_ptr<IClock> clock_; /**< 时钟抽象（为未来确定性测试注入） */
};

// ============================================================================
// 公共接口实现
// ============================================================================

BitmapOverlay::BitmapOverlay(const OverlayParams& params, std::shared_ptr<IClock> clock)
    : impl_(std::make_unique<Impl>(params, std::move(clock))) {}

BitmapOverlay::~BitmapOverlay() = default;

Result<void> BitmapOverlay::apply(FrameBuffer& frame) { return impl_->apply(frame); }

}  // namespace camera_toolkit
