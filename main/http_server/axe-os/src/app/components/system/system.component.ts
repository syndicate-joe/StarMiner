import { Component, OnInit, OnDestroy } from '@angular/core';
import { Observable, Subject, combineLatest, switchMap, shareReplay, first, takeUntil, map, timer } from 'rxjs';
import { HttpErrorResponse } from '@angular/common/http';
import { ToastrService } from 'ngx-toastr';
import { SystemService } from 'src/app/services/system.service';
import { LoadingService } from 'src/app/services/loading.service';
import { DateAgoPipe } from 'src/app/pipes/date-ago.pipe';
import { ByteSuffixPipe } from 'src/app/pipes/byte-suffix.pipe';
import { IRuntimeErrorCode, ISystemInfo } from 'src/models/ISystemInfo';
import { isRuntimeFaultCode } from 'src/models/runtime-error-display';
import { ISystemASIC } from 'src/models/ISystemASIC';
import { INetworkDiagnostics } from 'src/models/INetworkDiagnostics';

type TableRow = {
  label: string;
  value: string;
  class?: string;
  valueClass?: string;
  isSensitiveData?: boolean;
  tooltip?: string;
}

type CombinedData = {
  info: ISystemInfo,
  asic: ISystemASIC
};

type RuntimeErrorRow = {
  time: string;
  code: string;
  reason: string;
};

@Component({
  selector: 'app-system',
  templateUrl: './system.component.html',
})
export class SystemComponent implements OnInit, OnDestroy {
  public info$: Observable<ISystemInfo>;
  public asic$: Observable<ISystemASIC>;
  public networkDiagnostics$: Observable<INetworkDiagnostics>;
  public combinedData$: Observable<{ info: ISystemInfo, asic: ISystemASIC }>

  private destroy$ = new Subject<void>();

  constructor(
    private systemService: SystemService,
    private loadingService: LoadingService,
    private toastr: ToastrService,
  ) {
    this.info$ = timer(0, 5000).pipe(
      switchMap(() => this.systemService.getInfo()),
      shareReplay({ refCount: true, bufferSize: 1 })
    );

    this.asic$ = this.systemService.getAsicSettings().pipe(
      shareReplay({ refCount: true, bufferSize: 1 })
    );

    this.networkDiagnostics$ = timer(0, 5000).pipe(
      switchMap(() => this.systemService.getNetworkDiagnostics()),
      shareReplay({ refCount: true, bufferSize: 1 })
    );

    this.combinedData$ = combineLatest([this.info$, this.asic$]).pipe(
      map(([info, asic]) => ({ info, asic }))
    );
  }

  ngOnInit() {
    this.loadingService.loading$.next(true);

    this.combinedData$
      .pipe(first(), takeUntil(this.destroy$))
      .subscribe({
        next: () => this.loadingService.loading$.next(false)
      });
  }

  ngOnDestroy() {
    this.destroy$.next();
    this.destroy$.complete();
  }

  getWifiRssiColor(rssi: number): string {
    if (rssi > -50) return 'text-green-500';
    if (rssi <= -50 && rssi > -60) return 'text-blue-500';
    if (rssi <= -60 && rssi > -70) return 'text-orange-500';

    return 'text-red-500';
  }

  getWifiRssiTooltip(rssi: number): string {
    if (rssi > -50) return 'Excellent';
    if (rssi <= -50 && rssi > -60) return 'Good';
    if (rssi <= -60 && rssi > -70) return 'Fair';

    return 'Weak';
  }

  getSystemRows(data: CombinedData): TableRow[] {
    return [
      { label: 'Device Model', value: data.asic.deviceModel || 'Other', valueClass: 'text-' + data.asic.swarmColor + '-500' },
      { label: 'Board Version', value: data.info.boardVersion },
      { label: 'ASIC Type', value: (data.asic.asicCount > 1 ? data.asic.asicCount + 'x ' : ' ') + data.asic.ASICModel, class: 'pb-3' },
      { label: 'Uptime', value: DateAgoPipe.transform(data.info.uptimeSeconds) },
      { label: 'Reset Reason', value: data.info.resetReason, class: 'pb-3' },
      { label: 'Voltage Tuning Stage', value: this.getVoltageTuningStage(data.info.vtStage), class: 'pb-3' },
      { label: 'Wi-Fi SSID', value: data.info.ssid, isSensitiveData: true },
      { label: 'Wi-Fi Status', value: data.info.wifiStatus },
      { label: 'Wi-Fi RSSI', value: data.info.wifiRSSI + ' dBm', valueClass: this.getWifiRssiColor(data.info.wifiRSSI), tooltip: this.getWifiRssiTooltip(data.info.wifiRSSI) },
      { label: 'Wi-Fi IPv4', value: data.info.ipv4},
      { label: 'Wi-Fi IPv6', value: data.info.ipv6, class: 'pb-3', isSensitiveData: true},
      { label: 'MAC Address', value: data.info.macAddr, class: 'pb-3', isSensitiveData: true },
      { label: 'Free Heap Memory', value: ByteSuffixPipe.transform(data.info.freeHeap)},
      { label: '• Internal', value: ByteSuffixPipe.transform(data.info.freeHeapInternal)},
      { label: '• Spiram', value: ByteSuffixPipe.transform(data.info.freeHeapSpiram), class: 'pb-3' },
      { label: 'Firmware Version', value: data.info.version },
      { label: 'AxeOS Version', value: data.info.webVersion },
      { label: 'ESP-IDF Version', value: data.info.idfVersion },
    ];
  }

  getVoltageTuningStage(stage: ISystemInfo['vtStage']): string {
    switch (stage) {
      case 0: return 'Not active';
      case 1: return 'Screening';
      case 2: return 'Evaluation';
      case 3: return 'Monitoring';
      default: return '--';
    }
  }

  getServerStatusLabel(status: number): string {
    return status === 1 ? 'Online' : 'Offline';
  }

  getServiceStatusLabel(status: number): string {
    if (status === 1) return 'Online';
    if (status === 2) return 'Connecting';
    return 'Offline';
  }

  getServiceHealthLabel(health: number): string {
    if (health === 2) return 'Active';
    if (health === 1) return 'Idle';
    return 'Offline';
  }

  getNetworkDiagnosticRows(diag: INetworkDiagnostics): TableRow[] {
    return [
      { label: 'Server Status', value: this.getServerStatusLabel(diag.server.status) },
      { label: 'Server Login Valid', value: diag.server.loginValid ? 'Yes' : 'No' },
      { label: 'Server In Flight', value: diag.server.requestInflight ? 'Yes' : 'No' },
      { label: 'Server Last Operation', value: diag.server.lastOperation || '-', class: 'pb-3' },
      { label: 'Server Last Code', value: String(diag.server.lastHttpCode) },
      { label: 'Server Last Error', value: String(diag.server.lastErr) },
      { label: 'Server Last Elapsed', value: diag.server.lastElapsedMs + ' ms' },
      { label: 'Server Consecutive Failures', value: String(diag.server.consecutiveFailures), class: 'pb-3' },
      { label: 'Service Status', value: this.getServiceStatusLabel(diag.service.status) },
      { label: 'Service Health', value: this.getServiceHealthLabel(diag.service.health) },
      { label: 'Service Client ID', value: diag.service.clientId || '-', isSensitiveData: true },
      { label: 'Service Keepalive', value: diag.service.keepaliveS + ' s' },
      { label: 'Service Reconnect', value: diag.service.reconnectMs + ' ms' },
      { label: 'Service Last Errno', value: String(diag.service.lastDisconnectErrno) },
      { label: 'Service Duplicate Commands', value: String(diag.service.duplicateCmdCount), class: 'pb-3' },
      { label: 'DNS Last Target', value: diag.dns.lastTarget || '-' },
      { label: 'DNS OK / Fail', value: diag.dns.okCount + ' / ' + diag.dns.failCount },
      { label: 'DNS First Fail Tick', value: diag.dns.firstFailMs ? diag.dns.firstFailMs + ' ms' : '-' },
    ];
  }

  getRuntimeErrorRows(info: ISystemInfo): RuntimeErrorRow[] {
    const errors = info['error-code'] || [];
    return errors.map((error: IRuntimeErrorCode) => {
      const code = Object.keys(error).find((key) => key !== 'reason') || '';
      return {
        time: code ? error[code] : '',
        code,
        reason: error.reason || '-',
      };
    }).filter((row) => isRuntimeFaultCode(row.code));
  }

  identifyDevice(): void {
    this.systemService.identify()
      .pipe(this.loadingService.lockUIUntilComplete())
      .subscribe({
        next: (result) => {
          this.toastr.success(result);
        },
        error: (err: HttpErrorResponse) => {
          this.toastr.error(`Could not identify device. ${err.message}`);
        }
      });
  }
}
