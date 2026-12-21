import { CanActivateFn, Router, UrlTree } from '@angular/router';
import { inject } from '@angular/core';
import { Observable, map, catchError, of, retry, timer } from 'rxjs';
import { SystemService } from '../services/system.service';

export const ApModeGuard: CanActivateFn = (_route, state): Observable<boolean | UrlTree> => {
  const systemService = inject(SystemService);
  const router = inject(Router);
  const allowInApMode = state.url === '/home' || state.url.startsWith('/home?');

  return systemService.getBindingStatus().pipe(
    retry({ count: 2, delay: () => timer(300) }),
    map((info) => {
      if (info.apEnabled && !allowInApMode) {
        return router.createUrlTree(['/ap']);
      }

      return true;
    }),
    catchError(() => of(true))
  );
};
