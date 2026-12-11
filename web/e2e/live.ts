import { expect, type Page } from "@playwright/test";

/**
 * Open a device's details on the live plan by clicking its dot (a camera's recorder view opens the whole
 * camera). Leaves them open if they already are: a second click would close them.
 */
export async function openDevice(page: Page, dot: string, shows = dot): Promise<void> {
  if (await page.getByTestId(`health-${shows}`).isVisible()) return;
  await page.getByTestId(`device-${dot}`).click();
  await expect(page.getByTestId(`health-${shows}`)).toBeVisible();
}
