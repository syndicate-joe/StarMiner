import { ComponentFixture, TestBed } from '@angular/core/testing';
import { BehaviorSubject, firstValueFrom, of, Subject, throwError } from 'rxjs';
import { SimpleChange } from '@angular/core';
import { HttpErrorResponse } from '@angular/common/http';
import { By } from '@angular/platform-browser';
import { provideNoopAnimations } from '@angular/platform-browser/animations';
import { ActivatedRoute, Params } from '@angular/router';
import { AppModule } from 'src/app/app.module';
import { SystemService } from 'src/app/services/system.service';
import { ISystemASIC } from 'src/models/ISystemASIC';
import { ISystemInfo } from 'src/models/ISystemInfo';
import { EditComponent } from './edit.component';

describe('EditComponent settings', () => {
  let fixture: ComponentFixture<EditComponent>;
  let component: EditComponent;
  let service: SystemService;
  let info: ISystemInfo;
  let asic: ISystemASIC;
  let save: jasmine.Spy;

  beforeEach(async () => {
    await TestBed.configureTestingModule({ imports: [AppModule], providers: [provideNoopAnimations()] }).compileComponents();
    service = TestBed.inject(SystemService);
    info = await firstValueFrom(service.getInfo());
    spyOn(service, 'getInfo').and.callFake(() => of(info));
    asic = {
      ASICModel: 'BM1370', deviceModel: 'Gamma', swarmColor: 'purple', asicCount: 1,
      defaultFrequency: 1000, frequencyOptions: [900, 1000, 1100],
      defaultVoltage: 1350, voltageOptions: [1300, 1350, 1400]
    };
    spyOn(service, 'getAsicSettings').and.callFake(() => of(asic));
    save = spyOn(service, 'updateSystem').and.returnValue(of({}));
    fixture = TestBed.createComponent(EditComponent);
    component = fixture.componentInstance;
  });

  afterEach(async () => {
    if (fixture.componentRef.hostView.destroyed) return;
    component.cancelTuningSave();
    component.closeVoltagePoints();
    fixture.detectChanges();
    await fixture.whenRenderingDone();
  });

  const point = {frequency_mhz: 1000, voltage_mv: 1300, ceiling_mv: 1400, baseline_ghs: 2040};

  for (const boardVersion of ['601a-5', '602a-5', '601a-3']) {
    it(`applies the automatic fan range for ${boardVersion}`, () => {
      info.boardVersion = boardVersion;
      info.minFanSpeed = boardVersion === '601a-3' ? 25 : 10;
      info.autofanspeed = 1;
      info.voltageTuningEnabled = false;
      fixture.detectChanges();

      const control = component.form.get('minfanspeed')!;
      expect(control.value).toBe(info.minFanSpeed);
      const slider = fixture.debugElement.query(By.css('[formControlName="minfanspeed"]'));
      expect(slider.componentInstance.min).toBe(0);
      expect(slider.componentInstance.max).toBe(99);

      control.setValue(-1);
      expect(control.invalid).toBeTrue();
      control.setValue(100);
      expect(control.invalid).toBeTrue();
      control.markAsDirty();
      expect(component.isRestartRequired).toBe(boardVersion === '601a-3');
      for (const valid of [0, 99]) {
        control.setValue(valid);
        expect(control.valid).toBeTrue();
        component.updateSystem();
        expect(save.calls.mostRecent().args[1].minfanspeed).toBe(valid);
      }
    });
  }

  it('hides and omits fan settings while voltage tuning is enabled, then restores the prior selections', () => {
    info.voltageTuningEnabled = false;
    info.autofanspeed = 1;
    info.temptarget = 55;
    info.minFanSpeed = 40;
    info.manualFanSpeed = 85;
    fixture.detectChanges();
    const host = fixture.nativeElement as HTMLElement;
    const tuning = component.form.get('voltageTuningEnabled')!;
    const minimum = component.form.get('minfanspeed')!;
    minimum.markAsDirty();
    tuning.setValue(true);
    fixture.detectChanges();

    for (const name of ['autofanspeed', 'temptarget', 'minfanspeed', 'manualFanSpeed']) {
      expect(host.querySelector(`[formControlName="${name}"]`)).toBeNull();
      expect(component.form.get(name)!.disabled).toBeTrue();
    }
    expect(component.isRestartRequired).toBeFalse();
    component.updateSystem();
    const auto = save.calls.mostRecent().args[1];
    expect(auto.voltageTuningEnabled).toBeTrue();
    for (const name of ['autofanspeed', 'temptarget', 'minfanspeed', 'manualFanSpeed']) {
      expect(auto[name]).toBeUndefined();
    }

    tuning.setValue(false);
    fixture.detectChanges();
    expect(host.querySelector('[formControlName="temptarget"]')).toBeTruthy();
    expect(host.querySelector('[formControlName="minfanspeed"]')).toBeTruthy();
    expect(minimum.value).toBe(40);
    component.form.get('autofanspeed')!.setValue(false);
    fixture.detectChanges();
    expect(host.querySelector('[formControlName="manualFanSpeed"]')).toBeTruthy();
    component.updateSystem();
    expect(save.calls.mostRecent().args[1]).toEqual(jasmine.objectContaining({
      voltageTuningEnabled: false, autofanspeed: false, minfanspeed: 40, temptarget: 55, manualFanSpeed: 85,
    }));
  });

  it('keeps the fan settings available with voltage tuning enabled on older firmware', () => {
    info.voltageTuningEnabled = true;
    delete info.voltageTuningForcesAutoFan;
    info.autofanspeed = 1;
    fixture.detectChanges();
    const host = fixture.nativeElement as HTMLElement;
    for (const name of ['autofanspeed', 'temptarget', 'minfanspeed']) {
      expect(host.querySelector(`[formControlName="${name}"]`)).toBeTruthy();
      expect(component.form.get(name)!.enabled).toBeTrue();
    }
    component.form.get('temptarget')!.setValue(55);
    component.updateSystem();
    expect(save.calls.mostRecent().args[1]).toEqual(jasmine.objectContaining({
      voltageTuningEnabled: true, autofanspeed: true, temptarget: 55,
    }));
  });

  it('omits the retired cooling control and API-only warmup settings', () => {
    Object.assign(info, {coolingTemp: 30, vtWarmupSec: 60});
    fixture.detectChanges();
    for (const key of ['coolingTemp', 'vtWarmupSec']) {
      expect(component.form.contains(key)).toBeFalse();
    }
    expect(fixture.nativeElement.querySelector('#coolingTemp')).toBeNull();
    component.updateSystem();
    for (const key of ['coolingTemp', 'vtWarmupSec']) {
      expect(save.calls.mostRecent().args[1][key]).toBeUndefined();
    }
  });

  it('shows and saves the normal tuning target only while automatic tuning is enabled', () => {
    info.voltageTuningEnabled = false;
    info.voltageTuningForcesAutoFan = true;
    info.vtTargetTemp = 63;
    fixture.detectChanges();
    const field = component.form.get('vtTargetTemp')!;
    expect(field.disabled).toBeTrue();
    expect(fixture.debugElement.query(By.css('p-slider[formControlName="vtTargetTemp"]'))).toBeNull();
    component.updateSystem();
    expect(save.calls.mostRecent().args[1].vtTargetTemp).toBeUndefined();
    save.calls.reset();

    component.form.get('voltageTuningEnabled')!.setValue(true);
    fixture.detectChanges();
    const slider = fixture.debugElement.query(By.css('p-slider[formControlName="vtTargetTemp"]'));
    expect(slider.componentInstance.min).toBe(60);
    expect(slider.componentInstance.max).toBe(66);
    expect(slider.componentInstance.step).toBe(1);
    const handle: HTMLElement = slider.nativeElement.querySelector('[role="slider"]');
    expect(handle.getAttribute('aria-valuenow')).toBe('63');
    handle.dispatchEvent(new KeyboardEvent('keydown', {code: 'ArrowRight', bubbles: true}));
    fixture.detectChanges();
    expect(field.value).toBe(64);
    expect(slider.nativeElement.parentElement.textContent).toContain('64 °C');
    field.setValue(66.5);
    component.updateSystem();
    expect(save).not.toHaveBeenCalled();
    field.setValue(66);
    field.markAsDirty();
    expect(component.isRestartRequired).toBeFalse();
    component.updateSystem();
    expect(save.calls.mostRecent().args[1].vtTargetTemp).toBe(66);
  });

  it('hides the tuning target with firmware that did not report it', () => {
    info.voltageTuningEnabled = true;
    delete info.vtTargetTemp;
    fixture.detectChanges();
    expect(component.form.get('vtTargetTemp')).toBeNull();
    expect(fixture.debugElement.query(By.css('p-slider[formControlName="vtTargetTemp"]'))).toBeNull();
    component.updateSystem();
    expect(save.calls.mostRecent().args[1].vtTargetTemp).toBeUndefined();
  });

  it('shows List beside the label in both frequency editors, only when tuning is enabled', async () => {
    info.voltageTuningEnabled = true;
    const load = spyOn(service, 'getVoltageTuningMemory').and.returnValue(of({capacity: 32, points: [point]}));
    fixture.detectChanges();
    for (const unlocked of [false, true]) {
      component.settingsUnlocked = unlocked;
      fixture.detectChanges();
      const button = fixture.nativeElement.querySelector('.voltage-points-list') as HTMLButtonElement;
      expect(button.type).toBe('button');
      expect(button.previousElementSibling?.textContent).toContain('Frequency');
      expect(getComputedStyle(button).backgroundColor).toBe('rgba(0, 0, 0, 0)');
      expect(getComputedStyle(button).borderTopWidth).toBe('1px');
      expect(getComputedStyle(button).borderTopStyle).toBe('solid');
      expect(parseFloat(getComputedStyle(button).paddingLeft)).toBeGreaterThan(0);
      button.click();
      expect(load).toHaveBeenCalledWith('');
      expect(component.voltagePointsVisible).toBeTrue();
      expect(save).not.toHaveBeenCalled();
      component.closeVoltagePoints();
    }
    component.form.get('voltageTuningEnabled')!.setValue(false);
    fixture.detectChanges();
    expect(fixture.nativeElement.querySelector('.voltage-points-list')).toBeNull();
    await fixture.whenRenderingDone();
    fixture.destroy();
  });

  it('uses the target URI for deletion and confirmed clear without saving settings', () => {
    const load = spyOn(service, 'getVoltageTuningMemory').and.returnValues(
      of({capacity: 32, points: [point, {...point, frequency_mhz: 900}]}),
      of({capacity: 32, points: [point]}), of({capacity: 32, points: []}));
    const update = spyOn(service, 'updateVoltageTuningMemory').and.returnValue(of({success: true}));
    fixture.detectChanges();
    component.uri = 'http://192.168.31.33';
    component.openVoltagePoints(new Event('click'));
    expect(component.voltagePoints[0].frequency_mhz).toBe(900);
    component.deleteVoltagePoint(component.voltagePoints[0]);
    expect(update).toHaveBeenCalledWith(component.uri, 'delete', 900);
    component.clearVoltagePoints();
    expect(update.calls.count()).toBe(1);
    component.confirmClearVoltagePoints = true;
    component.clearVoltagePoints();
    expect(update).toHaveBeenCalledWith(component.uri, 'clear', undefined);
    expect(load.calls.allArgs().every(args => args[0] === component.uri)).toBeTrue();
    expect(component.voltagePoints.length).toBe(0);
    expect(component.voltagePointsBusy).toBeFalse();
    expect(save).not.toHaveBeenCalled();
  });

  it('keeps records after a failed delete and reports unsupported firmware', () => {
    const load = spyOn(service, 'getVoltageTuningMemory').and.returnValue(of({capacity: 32, points: [point]}));
    spyOn(service, 'updateVoltageTuningMemory').and.returnValue(throwError(() => new HttpErrorResponse({status: 500})));
    fixture.detectChanges();
    component.openVoltagePoints(new Event('click'));
    component.deleteVoltagePoint(point);
    expect(component.voltagePoints).toEqual([point]);
    expect(component.voltagePointsError).toContain('Could not update');
    expect(component.voltagePointsBusy).toBeFalse();
    load.and.returnValue(throwError(() => new HttpErrorResponse({status: 404})));
    component.refreshVoltagePoints();
    expect(component.voltagePointsError).toContain('not supported');
    expect(component.voltagePointsLoading).toBeFalse();
    load.and.returnValue(of({} as any));
    component.refreshVoltagePoints();
    expect(component.voltagePointsError).toContain('Could not load');
  });

  it('cancels pending results on URI changes, dialog close and component destroy', () => {
    const pending = new Subject<any>();
    spyOn(service, 'getVoltageTuningMemory').and.returnValue(pending);
    fixture.detectChanges();
    component.openVoltagePoints(new Event('click'));
    expect(component.voltagePointsLoading).toBeTrue();
    component.uri = 'http://other-device';
    component.ngOnChanges({uri: new SimpleChange('', component.uri, false)});
    pending.next({capacity: 32, points: [point]});
    expect(component.voltagePoints).toEqual([]);
    expect(component.voltagePointsVisible).toBeFalse();
    component.openVoltagePoints(new Event('click'));
    component.closeVoltagePoints();
    pending.next({capacity: 32, points: [point]});
    expect(component.voltagePoints).toEqual([]);
    component.openVoltagePoints(new Event('click'));
    fixture.destroy();
    pending.next({capacity: 32, points: [point]});
    expect(component.voltagePoints).toEqual([]);
    expect(component.voltagePointsLoading).toBeFalse();
  });

  it('uses board voltage dropdowns for independent tuning bounds', () => {
    info.voltageTuningEnabled = true;
    info.vtSearchDirection = 'down';
    info.vtMinVoltageMv = 1000;
    info.vtMaxVoltageMv = 1375;
    info.coreVoltage = 1150;
    fixture.detectChanges();

    const lower = fixture.debugElement.query(By.css('p-dropdown[formControlName="vtMinVoltageMv"]'));
    const upper = fixture.debugElement.query(By.css('p-dropdown[formControlName="vtMaxVoltageMv"]'));
    expect(lower.componentInstance.options.map((option: { value: number }) => option.value)).toEqual([1000, 1300, 1350, 1400]);
    expect(upper.componentInstance.options.map((option: { value: number }) => option.value)).toEqual([1300, 1350, 1375, 1400]);
    expect(fixture.debugElement.query(By.css('[formControlName="coreVoltage"]'))).toBeNull();

    const lowerControl = component.form.get('vtMinVoltageMv')!;
    lowerControl.setValue(1375);
    expect(component.form.hasError('voltageTuningRange')).toBeTrue();
    lowerControl.setValue(1300);
    expect(component.form.valid).toBeTrue();
    component.updateSystem();
    expect(save).not.toHaveBeenCalled();
    component.confirmTuningSave();
    expect(save.calls.mostRecent().args[1]).toEqual(jasmine.objectContaining({
      coreVoltage: 1150, vtMinVoltageMv: 1300, vtMaxVoltageMv: 1375, vtSearchDirection: 'down',
    }));
    lowerControl.setValue(null);
    component.form.get('vtMaxVoltageMv')!.setValue(1300.5);
    expect(component.form.invalid).toBeTrue();
    component.form.get('voltageTuningEnabled')!.setValue(false);
    fixture.detectChanges();
    expect(lowerControl.disabled).toBeTrue();
    expect(component.form.valid).toBeTrue();
    expect(fixture.debugElement.query(By.css('[formControlName="coreVoltage"]'))).not.toBeNull();
    expect(fixture.debugElement.query(By.css('[formControlName="vtMaxVoltageMv"]'))).toBeNull();
    component.updateSystem();
    const fixedSettings = save.calls.mostRecent().args[1];
    expect(fixedSettings.voltageTuningEnabled).toBeFalse();
    expect(fixedSettings.coreVoltage).toBe(1150);
    expect(fixedSettings.vtMinVoltageMv).toBeUndefined();
    expect(fixedSettings.vtMaxVoltageMv).toBeUndefined();
    expect(fixedSettings.vtSearchDirection).toBeUndefined();
    component.form.get('voltageTuningEnabled')!.setValue(true);
    expect(lowerControl.value).toBeNull();
    expect(lowerControl.hasError('required')).toBeTrue();
    expect(component.form.get('vtMaxVoltageMv')!.hasError('voltageInteger')).toBeTrue();
    expect(component.form.invalid).toBeTrue();
  });

  for (const [board, defaultVoltage] of [['602a-5', 1320], ['601a-3', 1150]] as const) {
    it(`shows the ${board} core voltage default in Search Max while retaining the saved upper bound`, () => {
      info.boardVersion = board;
      info.voltageTuningEnabled = true;
      info.vtSearchDirection = 'down';
      info.vtMinVoltageMv = 1000;
      info.vtMaxVoltageMv = 1200;
      info.coreVoltage = 1200;
      (service.getAsicSettings as jasmine.Spy).and.returnValue(of({
        ASICModel: 'BM1370', deviceModel: 'Gamma', swarmColor: 'purple', asicCount: 1,
        defaultFrequency: 1000, frequencyOptions: [900, 1000, 1100],
        defaultVoltage, voltageOptions: [1000, 1150, 1200, 1320]
      }));
      fixture.detectChanges();

      const upper = fixture.debugElement.query(By.css('p-dropdown[formControlName="vtMaxVoltageMv"]'));
      expect(upper.componentInstance.options).toEqual(component.dropdownVoltage);
      expect(upper.componentInstance.options).toContain({name: `${defaultVoltage} (Default)`, value: defaultVoltage});
      expect(upper.componentInstance.options).toContain({name: '1200', value: 1200});
      expect(component.form.get('vtMaxVoltageMv')!.value).toBe(1200);
      component.updateSystem();
      expect(component.pendingTuningSave).toBeUndefined();
      expect(save.calls.mostRecent().args[1].vtMaxVoltageMv).toBe(1200);
    });
  }

  it('edits tuning bounds as integer inputs in ?oc= mode and confirms valid custom bounds', () => {
    info.voltageTuningEnabled = true;
    info.vtSearchDirection = 'down';
    info.vtMinVoltageMv = 1000;
    info.vtMaxVoltageMv = 1350;
    fixture.detectChanges();
    expect(fixture.debugElement.queryAll(By.css('p-dropdown[formControlName^="vt"]')).length).toBe(2);

    const queryParams = fixture.debugElement.injector.get(ActivatedRoute).queryParams as BehaviorSubject<Params>;
    queryParams.next({oc: ''});
    fixture.detectChanges();
    expect(save.calls.mostRecent().args[1]).toEqual({overclockEnabled: 1});
    save.calls.reset();

    const host: HTMLElement = fixture.nativeElement;
    const min = host.querySelector<HTMLInputElement>('input#vtMinVoltageMv')!;
    const max = host.querySelector<HTMLInputElement>('input#vtMaxVoltageMv')!;
    expect(min.type).toBe('number');
    expect(max.type).toBe('number');
    expect(host.querySelectorAll('p-dropdown[formControlName^="vt"]').length).toBe(0);
    expect(max.max).toBe('65535');
    const typeVoltage = (input: HTMLInputElement, value: number) => {
      input.value = String(value);
      input.dispatchEvent(new Event('input', {bubbles: true}));
    };

    typeVoltage(min, 1105);
    typeVoltage(max, 1105);
    expect(component.form.hasError('voltageTuningRange')).toBeTrue();
    component.updateSystem();
    expect(save).not.toHaveBeenCalled();
    expect(component.pendingTuningSave).toBeUndefined();

    typeVoltage(max, 1333.5);
    expect(component.form.get('vtMaxVoltageMv')!.hasError('voltageInteger')).toBeTrue();
    typeVoltage(max, 1333);
    expect(component.form.valid).toBeTrue();
    component.updateSystem();
    expect(save).not.toHaveBeenCalled();
    component.confirmTuningSave();
    expect(save.calls.mostRecent().args[1]).toEqual(jasmine.objectContaining({vtMinVoltageMv: 1105, vtMaxVoltageMv: 1333}));

    component.toggleOverclockMode(false);
    queryParams.next({});
    fixture.detectChanges();
    expect(component.dropdownTuningMaxVoltage).toContain({name: '1333 (Custom)', value: 1333});
    expect(host.querySelectorAll('p-dropdown[formControlName^="vt"]').length).toBe(2);
  });

  it('validates custom bounds against the limits reported by the device', () => {
    info.voltageTuningEnabled = true;
    info.vtSearchDirection = 'down';
    info.vtMinVoltageMv = 1000;
    info.vtMaxVoltageMv = 1350;
    asic.voltageTuningLimits = {minMv: 1000, maxMv: 2000};
    component.settingsUnlocked = true;
    fixture.detectChanges();

    const host: HTMLElement = fixture.nativeElement;
    const minimum = component.form.get('vtMinVoltageMv')!;
    const maximum = component.form.get('vtMaxVoltageMv')!;
    minimum.setValue(999);
    maximum.setValue(2001);
    fixture.detectChanges();
    expect(minimum.hasError('min')).toBeTrue();
    expect(maximum.hasError('max')).toBeTrue();
    expect(host.querySelectorAll('.p-error').length).toBe(2);
    expect(host.textContent).toContain('Enter a whole number from 1000 to 2000 mV.');
    component.updateSystem();
    expect(component.pendingTuningSave).toBeUndefined();
    expect(save).not.toHaveBeenCalled();

    minimum.setValue(1000);
    maximum.setValue(2000);
    expect(component.form.valid).toBeTrue();
    component.updateSystem();
    component.confirmTuningSave();
    expect(save.calls.mostRecent().args[1].vtMaxVoltageMv).toBe(2000);
  });

  it('uses Save as the only submit action even with Restart enabled in overclock mode', () => {
    info.overclockEnabled = 1;
    info.voltageTuningEnabled = true;
    info.vtSearchDirection = 'down';
    info.vtMinVoltageMv = 1000;
    info.vtMaxVoltageMv = 1350;
    const restart = spyOn(component, 'restart');
    fixture.detectChanges();
    component.savedChanges = true;
    const form: HTMLFormElement = fixture.nativeElement.querySelector('form');
    const input = form.querySelector<HTMLInputElement>('#vtMaxVoltageMv')!;
    input.value = '1355';
    input.dispatchEvent(new Event('input', {bubbles: true}));
    fixture.detectChanges();

    const buttons = Array.from(form.querySelectorAll('button'));
    const submitButtons = buttons.filter(button => button.type === 'submit');
    expect(submitButtons.map(button => button.textContent?.trim())).toEqual(['Save']);
    expect(buttons.find(button => button.textContent?.trim() === 'Restart')?.disabled).toBeFalse();
    submitButtons[0].click();
    expect(restart).not.toHaveBeenCalled();
    expect(save).not.toHaveBeenCalled();
    expect(component.pendingTuningSave?.vtMaxVoltageMv).toBe(1355);
  });

  it('confirms clearing only the target voltage point when saved tuning settings change', () => {
    info.voltageTuningEnabled = true;
    info.vtSearchDirection = 'down';
    info.vtMinVoltageMv = 1000;
    info.vtMaxVoltageMv = 1350;
    fixture.detectChanges();

    const nextFrequency = info.frequency === 900 ? 1000 : 900;
    const frequency = component.form.get('frequency')!;
    frequency.setValue(nextFrequency);
    component.updateSystem();
    fixture.detectChanges();
    const dialog = document.body.querySelector('.tuning-save-cancel')!.closest('[role="dialog"]')!;
    const message = document.getElementById(dialog.getAttribute('aria-labelledby')!);
    expect(message?.textContent).toContain(`saved voltage point for ${nextFrequency} MHz`);
    expect(dialog.querySelector('.p-dialog-header')).toBeNull();
    const buttons = dialog.querySelectorAll<HTMLButtonElement>('button');
    expect(Array.from(buttons, button => button.textContent?.trim())).toEqual(['Cancel', 'Save']);
    expect(save).not.toHaveBeenCalled();
    buttons[0].click();
    expect(frequency.value).toBe(nextFrequency);
    expect(component.pendingTuningSave).toBeUndefined();
    expect(save).not.toHaveBeenCalled();
    fixture.detectChanges();

    component.updateSystem();
    fixture.detectChanges();
    document.body.querySelector<HTMLButtonElement>('.tuning-save-confirm')!.click();
    component.confirmTuningSave();
    expect(save.calls.count()).toBe(1);
    expect(save.calls.mostRecent().args[1].frequency).toBe(nextFrequency);
    component.updateSystem();
    expect(component.pendingTuningSave).toBeUndefined();
    expect(save.calls.count()).toBe(2);
  });

  it('keeps both confirmation button labels white and uses the page button theme', () => {
    info.voltageTuningEnabled = true;
    info.vtSearchDirection = 'down';
    info.vtMinVoltageMv = 1000;
    info.vtMaxVoltageMv = 1350;
    fixture.detectChanges();
    component.form.get('frequency')!.setValue(info.frequency === 1100 ? 1000 : 1100);
    component.updateSystem();
    fixture.detectChanges();

    const content = document.body.querySelector('.tuning-save-confirm')!.closest<HTMLElement>('.p-dialog-content')!;
    const pageSave = (fixture.nativeElement as HTMLElement).querySelector<HTMLButtonElement>('button.btn-primary')!;

    for (const accent of ['#F7931A', '#F80421', '#2196f3', '#4caf50', '#b340fa']) {
      content.style.setProperty('--button-bg', accent);
      pageSave.style.setProperty('--button-bg', accent);
      const pageStyle = getComputedStyle(pageSave);
      content.querySelectorAll('button').forEach(button => {
        const buttonStyle = getComputedStyle(button);
        expect(buttonStyle.color).toBe('rgb(255, 255, 255)');
        expect(buttonStyle.backgroundColor).toBe(pageStyle.backgroundColor);
        expect(buttonStyle.fontSize).toBe(pageStyle.fontSize);
        expect(buttonStyle.padding).toBe(pageStyle.padding);
        expect(buttonStyle.borderRadius).toBe(pageStyle.borderRadius);
        button.focus();
        expect(getComputedStyle(button).color).toBe('rgb(255, 255, 255)');
        button.blur();
      });
    }
    component.cancelTuningSave();
    fixture.detectChanges();
  });

  it('uses a single compact theme style for all saved voltage list actions', () => {
    spyOn(service, 'getVoltageTuningMemory').and.returnValue(of({capacity: 32, points: [point]}));
    fixture.detectChanges();
    component.openVoltagePoints(new Event('click'));
    fixture.detectChanges();

    const clear = document.body.querySelector<HTMLButtonElement>('.voltage-points-action')!;
    const dialog = clear.closest<HTMLElement>('[role="dialog"]')!;
    dialog.style.width = '320px';
    clear.click();
    component.voltagePointsError = 'Could not update saved voltage points. Please retry.';
    fixture.detectChanges();

    const buttons = Array.from(dialog.querySelectorAll<HTMLButtonElement>('.voltage-points-action'));
    const pageSave = (fixture.nativeElement as HTMLElement).querySelector<HTMLButtonElement>('button.btn-primary')!;
    expect(buttons.map(button => button.textContent?.trim())).toEqual(['Clear', 'Cancel', 'Clear all', 'Retry', 'Delete']);
    for (const accent of ['#F7931A', '#F80421', '#2196f3', '#4caf50', '#b340fa']) {
      dialog.style.setProperty('--button-bg', accent);
      pageSave.style.setProperty('--button-bg', accent);
      const themeBackground = getComputedStyle(pageSave).backgroundColor;
      const reference = getComputedStyle(clear);
      for (const button of buttons) {
        const style = getComputedStyle(button);
        expect(style.color).toBe('rgb(255, 255, 255)');
        expect(style.backgroundColor).toBe(themeBackground);
        expect(style.fontSize).toBe(reference.fontSize);
        expect(style.padding).toBe(reference.padding);
        expect(style.borderRadius).toBe(reference.borderRadius);
        expect(button.offsetWidth).toBe(clear.offsetWidth);
        expect(button.offsetHeight).toBe(clear.offsetHeight);
      }
    }
    const confirmationActions = buttons[1].parentElement!;
    expect(confirmationActions.scrollWidth).toBeLessThanOrEqual(confirmationActions.clientWidth + 1);
    expect(dialog.querySelector('table')!.parentElement!.clientWidth).toBeLessThan(dialog.querySelector('table')!.scrollWidth);
    buttons[1].click();
    expect(component.confirmClearVoltagePoints).toBeFalse();
  });

  it('keeps legacy API error thresholds out of the settings form and save request', () => {
    info.voltageTuningEnabled = true;
    Object.assign(info, {vtErrMax: 0.5});
    Object.assign(info.selfTestParams, {vtErrMax: 3});
    Object.assign(info.finalTest2Params, {vtErrMax: 5});
    fixture.detectChanges();
    expect(component.form.contains('vtErrMax')).toBeFalse();
    expect(fixture.nativeElement.querySelector('#vtErrMax')).toBeNull();

    component.form.get('coreVoltage')!.setValue(1350);
    component.updateSystem();
    const payload = save.calls.mostRecent().args[1];
    expect(payload.coreVoltage).toBe(1350);
    expect(Object.keys(payload)).not.toContain('vtErrMax');
  });
});
