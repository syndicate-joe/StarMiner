// Display-only classification from protocol_yaml/modules/errors.yaml runtime_work.
// Keep in sync with main/runtime_error_display.h; checked by the host test.
const RUNTIME_FAULT_CODES = new Set([
  '31001', '31101', '31104', '31201', '31301', '31303', '31304', '31401',
  '31601', '31602', '31606', '31607', '32001', '32002', '32005',
  '33001', '33002', '33003', '33004', '33005', '33006',
  '35001', '35002', '37003',
]);

export function isRuntimeFaultCode(code: string): boolean {
  return RUNTIME_FAULT_CODES.has(code);
}
