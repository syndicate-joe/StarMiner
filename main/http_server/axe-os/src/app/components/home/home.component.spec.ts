import { HomeComponent } from './home.component';
import { ISystemInfo } from 'src/models/ISystemInfo';
import { TestBed } from '@angular/core/testing';
import { FormBuilder } from '@angular/forms';
import { BehaviorSubject, firstValueFrom } from 'rxjs';
import { AppModule } from 'src/app/app.module';
import { SystemService } from 'src/app/services/system.service';

describe('HomeComponent startup status', () => {
  // The formatter depends only on the current poll, not chart/services or component state.
  const component = Object.create(HomeComponent.prototype) as HomeComponent;
  const message = (info: Partial<ISystemInfo>) => component.startupMessage(info as ISystemInfo);

  it('hides the banner for legacy firmware and inactive stages', () => {
    expect(message({})).toBeNull();
    expect(message({ startup_status: 'none' })).toBeNull();
  });

  it('shows live ambient, including negative temperatures, while cooling', () => {
    expect(message({ startup_status: 'cooling', ambi_temp: 28.5 }))
      .toBe('Cooling — Ambient: 28.5 °C. Cooling in progress. Please wait.');
    expect(message({ startup_status: 'cooling', ambi_temp: -2.5 })).toContain('-2.5 °C');
  });

  it('shows unavailable ambient without inventing a temperature', () => {
    for (const ambi_temp of [undefined, null, NaN, Infinity]) {
      expect(message({ startup_status: 'cooling', ambi_temp })).toContain('-- °C');
    }
  });

  it('uses the runtime set voltage, preserving mV units and ignoring configuration/actual voltage', () => {
    expect(message({ startup_status: 'voltage_screening', startup_frequency_mhz: 1000,
      startup_voltage_mv: 1325, coreVoltage: 1.4, coreVoltageActual: 1.318 }))
      .toBe('VolScanning — 1000 MHz, set 1325 mV, ASIC -- °C. No optimal operating voltage is saved for this frequency. Searching normally. Please wait.');
    expect(message({ startup_status: 'voltage_screening' })).toContain('-- MHz, set -- mV');
  });

  it('shows initialization separately with a valid temperature or unavailable marker', () => {
    expect(message({startup_status: 'starting', startup_frequency_mhz: 1000, startup_voltage_mv: 1350,
      startup_asic_temp_c: 55.7})).toBe('Starting — 1000 MHz, set 1350 mV, ASIC 55.7 °C. Initializing the ASIC and ramping up frequency. Please wait.');
    expect(message({startup_status: 'starting'})).toContain('ASIC -- °C');
    expect(message({startup_status: 'starting'})).not.toContain('No optimal');
  });

  it('updates each poll and removes the completed or failed stage without stale parameters', () => {
    expect(message({ startup_status: 'cooling', ambi_temp: 29 })).toContain('Cooling');
    expect(message({ startup_status: 'voltage_screening', startup_frequency_mhz: 900,
      startup_voltage_mv: 1300 })).toContain('900 MHz, set 1300 mV');
    expect(message({ startup_status: 'voltage_screening', startup_frequency_mhz: 900,
      startup_voltage_mv: 1240 })).toContain('set 1240 mV');
    expect(message({ startup_status: 'none', startup_voltage_mv: 1240 })).toBeNull();
  });

  it('renders above existing warnings, wraps at mobile width and disappears on completion', async () => {
    spyOn(HomeComponent.prototype, 'ngOnInit');
    await TestBed.configureTestingModule({ imports: [AppModule] }).compileComponents();
    const fixture = TestBed.createComponent(HomeComponent);
    const home = fixture.componentInstance;
    home.form = new FormBuilder().group({ chartY1Data: 'hashrate', chartY2Data: 'power' });
    const info = await firstValueFrom(TestBed.inject(SystemService).getInfo());
    home.activePoolURL = info.stratumURL;
    home.activePoolPort = info.stratumPort;
    home.activePoolUser = info.stratumUser;
    const poll = new BehaviorSubject<ISystemInfo>({ ...info, startup_status: 'cooling', ambi_temp: 28.5 });
    home.info$ = poll;
    home.messages = [{ type: 'POWER_FAULT', severity: 'error', text: 'Existing fault' }];
    const host = fixture.nativeElement as HTMLElement;
    host.style.display = 'block';
    host.style.width = '360px';
    fixture.detectChanges();
    let banners = host.querySelectorAll('p-message');
    expect(banners[0].textContent).toContain('Cooling');
    expect(banners[1].textContent).toContain('Existing fault');
    poll.next({ ...info, startup_status: 'voltage_screening', startup_frequency_mhz: 1000, startup_voltage_mv: 1325 });
    fixture.detectChanges();
    banners = host.querySelectorAll('p-message');
    expect(banners[0].textContent).toContain('set 1325 mV');
    const banner = banners[0].querySelector('.p-inline-message') as HTMLElement;
    expect(banner.getBoundingClientRect().width).toBeLessThanOrEqual(361);
    expect(banners[1].textContent).toContain('Existing fault');
    poll.next({ ...info, startup_status: 'none' });
    fixture.detectChanges();
    banners = host.querySelectorAll('p-message');
    expect(banners.length).toBe(1);
    expect(banners[0].textContent).toContain('Existing fault');
    fixture.destroy();
    poll.complete();
  });
});
