/*
 ************************************************************************************
 * Copyright (c) [2025] ams-OSRAM AG                                                *
 *                                                                                  *
 * SPDX-License-Identifier: GPL-2.0 OR MIT                                          *
 *                                                                                  *
 * For the full license texts, see LICENSES-GPL-2.0.txt or LICENSES-MIT.TXT.        *
 ************************************************************************************
*/

#ifndef __AMS_TSL2521_COEFF_H
#define __AMS_TSL2521_COEFF_H


#define IR_CLEAR_RATIO_SCALE    1000
#define IR_DIV_CLEARA           186         /* 0.186 */
#define IR_DIV_CLEARB           491         /* 0.491 */

#define Q_LUX_FRAC_BITS         8
#define Q_COEFA_CLEAR           40          /* 0.1579  */
#define Q_COEFA_IR              -480        /* -1.8746 */
#define Q_COEFA_DGF             1919        /* 7.4977  */

#define Q_COEFB_CLEAR           95          /* 0.3706  */
#define Q_COEFB_IR              -49         /* -0.1922 */
#define Q_COEFB_DGF             544         /* 2.1261  */

#define Q_COEFC_CLEAR           631         /* 2.4657  */
#define Q_COEFC_IR              32          /* 0.1241 */
#define Q_COEFC_DGF             48          /* 0.186  */

#endif /* __AMS_TSL2521_COEFF_H */
