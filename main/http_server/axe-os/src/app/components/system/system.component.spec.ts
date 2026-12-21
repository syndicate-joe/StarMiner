import { ComponentFixture, TestBed, fakeAsync, tick } from '@angular/core/testing';
import { firstValueFrom, of } from 'rxjs';
import { AppModule } from 'src/app/app.module';
import { SystemService } from 'src/app/services/system.service';
import { ISystemInfo } from 'src/models/ISystemInfo';
import { SystemComponent } from './system.component';

describe('SystemComponent voltage tuning stage', () => {
  let fixture: ComponentFixture<SystemComponent>;
  let info: ISystemInfo;

  beforeEach(async () => {
    await TestBed.configureTestingModule({ imports: [AppModule] }).compileComponents();
    const service = TestBed.inject(SystemService);
    info = await firstValueFrom(service.getInfo());
    spyOn(service, 'getInfo').and.callFake(() => of(info));
    fixture = TestBed.createComponent(SystemComponent);
  });

  it('refreshes the stage name without a number using the existing info poll', fakeAsync(() => {
    info.vtStage = 1;
    fixture.detectChanges(); tick(1000); fixture.detectChanges();
    const row = () => Array.from((fixture.nativeElement as HTMLElement).querySelectorAll('tr'))
      .find(element => element.firstElementChild?.textContent?.trim() === 'Voltage Tuning Stage')!;
    expect(row().lastElementChild?.textContent?.trim()).toBe('Screening');
    for (const [stage, name] of [[2, 'Evaluation'], [3, 'Monitoring'], [0, 'Not active']] as const) {
      info.vtStage = stage;
      tick(5000); fixture.detectChanges();
      expect(row().lastElementChild?.textContent?.trim()).toBe(name);
    }
    delete info.vtStage;
    tick(5000); fixture.detectChanges();
    expect(row().lastElementChild?.textContent?.trim()).toBe('--');
    fixture.destroy();
  }));
});
