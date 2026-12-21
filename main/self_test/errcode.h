/*************************************************************************
	> File Name: errcode.h
	> Author: vincent
	> Mail: vincent@vincent.mail 
	> Created Time: Thu 30 Oct 2025 03:55:44 PM CST
 ************************************************************************/

#ifndef _ERRCODE_H_
#define _ERRCODE_H_

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 通用内部错误码定义
 *
 * 约定：
 *  = 0 表示成功
 *  < 0 表示错误（模块内部使用）
 *
 * 设计原则：
 *  - 错误码分层分段，方便模块扩展
 *  - 不依赖任何外部库
 *  - 可直接在 JSON / 日志 / HTTP 包中使用
 *
 * 取值范围约定：
 *    [-1, -99]     通用错误（所有模块通用）
 *    [-100, -199]  系统级错误（线程、内存、锁）
 *    [-200, -299]  设备/IO 错误
 *    [-300, -399]  配置/解析错误
 *    [-400, -499]  网络/通信错误
 *    [-900, -999]  保留（未来扩展）
 */

#define ERR_OK                     0    ///< 成功

/* 通用参数与状态错误 */
#define ERR_FAIL                   -1   ///< 通用失败
#define ERR_INVALID_PARAM          -2   ///< 参数无效
#define ERR_INVALID_STATE          -3   ///< 状态不正确
#define ERR_NULL_POINTER           -4   ///< 空指针
#define ERR_UNSUPPORTED            -5   ///< 不支持的操作
#define ERR_TIMEOUT                -6   ///< 超时
#define ERR_BUSY                   -7   ///< 资源忙
#define ERR_NOT_READY              -8   ///< 尚未初始化
#define ERR_NOT_FOUND              -9   ///< 未找到资源
#define ERR_DUPLICATE              -10  ///< 重复操作

/* 系统级错误 */
#define ERR_NO_MEMORY              -100 ///< 内存不足
#define ERR_THREAD_CREATE_FAIL     -101 ///< 线程创建失败
#define ERR_MUTEX_LOCK_FAIL        -102 ///< 互斥锁错误
#define ERR_QUEUE_FULL             -103 ///< 队列已满
#define ERR_QUEUE_EMPTY            -104 ///< 队列为空
#define ERR_OVERFLOW               -105 ///< 缓冲区溢出
#define ERR_UNDERFLOW              -106 ///< 数据不足

/* 文件 / 存储 */
#define ERR_FILE_IO                -200 ///< 文件读写错误
#define ERR_FILE_NOT_EXIST         -201 ///< 文件不存在
#define ERR_FILE_OPEN_FAIL         -202 ///< 文件打开失败
#define ERR_FILE_FORMAT            -203 ///< 文件格式错误
#define ERR_STORAGE_FULL           -204 ///< 存储空间不足

/* 配置 / 数据解析 */
#define ERR_JSON_PARSE_FAIL        -300 ///< JSON 解析失败
#define ERR_CONFIG_INVALID         -301 ///< 配置无效
#define ERR_CONFIG_MISSING         -302 ///< 配置缺失
#define ERR_DATA_CORRUPTED         -303 ///< 数据损坏
#define ERR_VALUE_OUT_OF_RANGE     -304 ///< 值超出范围

/* 通信 / 协议 */
#define ERR_COMM_SEND_FAIL         -400 ///< 发送失败
#define ERR_COMM_RECV_FAIL         -401 ///< 接收失败
#define ERR_COMM_DISCONNECTED      -402 ///< 通信断开
#define ERR_PROTOCOL_MISMATCH      -403 ///< 协议不匹配
#define ERR_PACKET_INVALID         -404 ///< 数据包无效
#define ERR_SOCKET_ERROR           -405 ///< Socket 错误
#define ERR_SECRET_KEY_INVALID         -406 ///< 数据包无效

/* 通用保留 */
#define ERR_UNKNOWN                -999 ///< 未知错误

/**
 * @brief 获取错误描述字符串（可用于日志/打印）
 */
const char *err_str(int code);

#ifdef __cplusplus
}
#endif

#endif /* _ERRCODE_H_ */
