import { NgModule } from '@angular/core';
import { RouterModule, Routes } from '@angular/router';

import { EntryComponent } from './components/entry/entry.component';
import { HomeComponent } from './components/home/home.component';
import { ApOnboardingComponent } from './components/ap-onboarding/ap-onboarding.component';
import { LogsComponent } from './components/logs/logs.component';
import { OnboardingHomeComponent } from './components/onboarding-home/onboarding-home.component';
import { SystemComponent } from './components/system/system.component';
import { UpdateComponent } from './components/update/update.component';
import { SettingsComponent } from './components/settings/settings.component';
import { NetworkComponent } from './components/network/network.component';
import { SwarmComponent } from './components/swarm/swarm.component';
import { DesignComponent } from './components/design/design.component';
import { PoolComponent } from './components/pool/pool.component';
import { AppLayoutComponent } from './layout/app.layout.component';
import { ApModeGuard } from './guards/ap-mode.guard';

const TITLE_PREFIX = 'AxeOS';

const routes: Routes = [
  {
      path: 'ap',
      component: AppLayoutComponent,
      children: [
        {
          path: '',
          component: ApOnboardingComponent,
          title: `${TITLE_PREFIX} Setup`,
        },
        {
          path: 'network',
          component: NetworkComponent,
          title: `${TITLE_PREFIX} Network`,
        }
      ]
  },
  {
    path: '',
    component: AppLayoutComponent,
    canActivate: [ApModeGuard],
    children: [
      {
        path: '',
        component: EntryComponent,
        title: TITLE_PREFIX,
      },
      {
        path: 'home',
        component: OnboardingHomeComponent,
        title: `${TITLE_PREFIX} Home`,
      },
      {
        path: 'dashboard',
        component: HomeComponent,
        title: `${TITLE_PREFIX} Dashboard`,
      },
      {
        path: 'logs',
        component: LogsComponent,
        title: `${TITLE_PREFIX} Logs`,
      },
      {
        path: 'system',
        component: SystemComponent,
        title: `${TITLE_PREFIX} System`,
      },
      {
        path: 'update',
        component: UpdateComponent,
        title: `${TITLE_PREFIX} Update`,
      },
      {
        path: 'network',
        component: NetworkComponent,
        title: `${TITLE_PREFIX} Network`,
      },
      {
        path: 'settings',
        component: SettingsComponent,
        title: `${TITLE_PREFIX} Settings`,
      },
      {
        path: 'swarm',
        component: SwarmComponent,
        title: `${TITLE_PREFIX} Swarm`,
      },
      {
        path: 'design',
        component: DesignComponent,
        title: `${TITLE_PREFIX} Theme`,
      },
      {
        path: 'pool',
        component: PoolComponent,
        title: `${TITLE_PREFIX} Pool`,
      }
    ]
  },

];

@NgModule({
  imports: [RouterModule.forRoot(routes)],
  exports: [RouterModule]
})
export class AppRoutingModule { }
