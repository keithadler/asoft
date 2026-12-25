10 DEF FN F(X) = X * 2
20 DIM A(3),B$(3)
30 A(1) = FN F(4): PRINT A(1)
40 DEF FN G(Q) = Q + FN F(Q)
50 A(2) = FN G(5) + A(1): PRINT A(2);A(1);A(3)
60 B$(2) = "Z" + STR$( FN G(1)) + C$(3): PRINT B$(2);B$(1);LEN(C$(3))
70 A(3) = D(4) + E: PRINT A(3);A(2)
