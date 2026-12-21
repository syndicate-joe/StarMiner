/*************************************************************************
	> File Name: ../src/errcode.c
	> Author: vincent
	> Mail: vincent@vincent.mail 
	> Created Time: Thu 30 Oct 2025 03:55:58 PM CST
 ************************************************************************/

#include "errcode.h"

const char *err_str(int code)
{
    switch (code) {
        case ERR_OK: return "OK";
        case ERR_FAIL: return "Operation failed";
        case ERR_INVALID_PARAM: return "Invalid parameter";
        case ERR_INVALID_STATE: return "Invalid state";
        case ERR_NULL_POINTER: return "Null pointer";
        case ERR_UNSUPPORTED: return "Unsupported operation";
        case ERR_TIMEOUT: return "Timeout";
        case ERR_BUSY: return "Resource busy";
        case ERR_NOT_READY: return "Not ready";
        case ERR_NOT_FOUND: return "Not found";
        case ERR_DUPLICATE: return "Duplicate";

        case ERR_NO_MEMORY: return "No memory";
        case ERR_THREAD_CREATE_FAIL: return "Thread create failed";
        case ERR_MUTEX_LOCK_FAIL: return "Mutex lock failed";
        case ERR_QUEUE_FULL: return "Queue full";
        case ERR_QUEUE_EMPTY: return "Queue empty";
        case ERR_OVERFLOW: return "Buffer overflow";
        case ERR_UNDERFLOW: return "Buffer underflow";

        case ERR_FILE_IO: return "File IO error";
        case ERR_FILE_NOT_EXIST: return "File not exist";
        case ERR_FILE_OPEN_FAIL: return "File open failed";
        case ERR_FILE_FORMAT: return "Invalid file format";
        case ERR_STORAGE_FULL: return "Storage full";

        case ERR_JSON_PARSE_FAIL: return "JSON parse failed";
        case ERR_CONFIG_INVALID: return "Invalid configuration";
        case ERR_CONFIG_MISSING: return "Missing configuration";
        case ERR_DATA_CORRUPTED: return "Data corrupted";
        case ERR_VALUE_OUT_OF_RANGE: return "Value out of range";

        case ERR_COMM_SEND_FAIL: return "Send failed";
        case ERR_COMM_RECV_FAIL: return "Receive failed";
        case ERR_COMM_DISCONNECTED: return "Disconnected";
        case ERR_PROTOCOL_MISMATCH: return "Protocol mismatch";
        case ERR_PACKET_INVALID: return "Invalid packet";
        case ERR_SOCKET_ERROR: return "Socket error";
        case ERR_SECRET_KEY_INVALID: return "error";

        default: return "Unknown error";
    }
}
